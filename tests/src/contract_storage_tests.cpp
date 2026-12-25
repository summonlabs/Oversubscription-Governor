// Durable storage: one case for each documented promise that was once broken.
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "framework.hpp"
#include "oversub/persistence.hpp"
#include "testutil.hpp"

using namespace oversub;
using namespace otest;

namespace {

Scenario storage_scenario() {
  Scenario scenario = Scenario::make(2, 10000, Ratio{2, 1}, 1000);
  scenario.mirror_guarantees();
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 2000);
  scenario.stamp(0);
  return scenario;
}

GovernorOptions storage_options(const TempDir& dir) {
  GovernorOptions options;
  options.state_directory = dir.path();
  options.sync_writes = false;
  return options;
}

StoreOptions plain_store(const TempDir& dir) {
  StoreOptions options;
  options.directory = dir.path();
  options.sync_writes = false;
  return options;
}

AuditRecord audit_record(u64 id) {
  AuditRecord record;
  record.id = AuditRecordId(id);
  record.tick = id;
  record.incarnation = IncarnationId(1);
  record.epoch = FabricEpoch(1);
  record.domain = OversubscriptionDomainId(1);
  record.domain_generation = DomainGeneration(1);
  record.policy_generation = PolicyGeneration(1);
  record.raw_outcome = Outcome::WithinPolicy;
  record.effective_outcome = Outcome::WithinPolicy;
  record.decision = DecisionId(id);
  record.decision_digest = sha256(std::to_string(id));
  record.summary = "WITHIN_POLICY";
  return record;
}

DurableState durable_state() {
  Scenario scenario = storage_scenario();
  compute_policy_digest(scenario.policy);
  DurableState state;
  state.revision = 1;
  state.incarnation = IncarnationId(1);
  state.epoch = FabricEpoch(1);
  state.policy = scenario.policy;
  state.policy_generation = scenario.policy.generation;
  state.policy_digest = scenario.policy.digest;
  return state;
}

DomainRuntimeState runtime_state(u64 domain) {
  DomainRuntimeState state;
  state.domain = OversubscriptionDomainId(domain);
  state.generation = DomainGeneration(1);
  return state;
}

// The files a killed process would leave behind at this moment.
void copy_store(const TempDir& from, const TempDir& to) {
  for (const char* name : {"state.bin", "journal.bin"}) {
    std::error_code ec;
    std::filesystem::copy_file(from.file(name), to.file(name),
                               std::filesystem::copy_options::overwrite_existing, ec);
  }
}

Status evaluate_domain_once(Governor& governor, u64 domain, Decision& decision) {
  EvaluationRequest request;
  request.domain = OversubscriptionDomainId(domain);
  return governor.evaluate(request, decision);
}

}  // namespace

// "Fences are durable": the fence of an epoch advance is newer than every
// journal record, so replaying the journal must not remove it.
TEST(contract_storage_epoch_fence_survives_a_restart) {
  TempDir dir("storage-epoch-fence");
  const Scenario scenario = storage_scenario();
  {
    Governor governor;
    REQUIRE(governor.open(storage_options(dir), scenario.policy).ok());
    REQUIRE(install_scenario(governor, scenario).ok());
    Decision decision;
    REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
    CHECK(!decision.fenced);
    REQUIRE(governor.advance_epoch(FabricEpoch(2)).ok());
    REQUIRE(governor.close().ok());
  }
  Governor governor;
  REQUIRE(governor.open(storage_options(dir), OversubscriptionPolicy{}).ok());
  DomainRuntimeState state;
  REQUIRE(governor.domain_state(OversubscriptionDomainId(1), state).ok());
  CHECK(state.fenced);
  CHECK_EQ(state.fence_reason, ReasonCode::EpochMismatch);
  CHECK_EQ(state.fence_epoch.value(), u64{2});
  CHECK_EQ(state.sticky_outcome, Outcome::Stale);
  CHECK(governor.close().ok());
}

// The state file already holds the fence of the last decision. Losing the last
// journal record must not bring back the unfenced state before it.
TEST(contract_storage_torn_tail_does_not_undo_a_saved_fence) {
  TempDir dir("storage-torn-fence");
  Scenario scenario = storage_scenario();
  {
    Governor governor;
    REQUIRE(governor.open(storage_options(dir), scenario.policy).ok());
    REQUIRE(install_scenario(governor, scenario).ok());
    Decision decision;
    REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
    CHECK(!decision.fenced);
    scenario.admissions.records.back().committed_capacity = 100000;
    scenario.admissions.generation = AdmissionSnapshotGeneration(2);
    scenario.stamp(0);
    REQUIRE(governor.ingest_admissions(scenario.admissions).status.ok());
    REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
    REQUIRE(decision.fenced);
    REQUIRE(governor.close().ok());
  }
  const std::string journal = dir.file("journal.bin");
  truncate_file(journal, file_size(journal) - 17);
  Governor governor;
  REQUIRE(governor.open(storage_options(dir), OversubscriptionPolicy{}).ok());
  DomainRuntimeState state;
  REQUIRE(governor.domain_state(OversubscriptionDomainId(1), state).ok());
  CHECK(state.fenced);
  CHECK_EQ(state.sticky_outcome, Outcome::EmergencyReduction);
  CHECK_EQ(state.last_decision.value(), u64{2});
  CHECK(governor.close().ok());
}

// Compaction drops old journal records. A fence that stands only in one of them
// has to reach the state file first.
TEST(contract_storage_compaction_keeps_an_unsaved_fence) {
  TempDir dir("storage-compact-fence");
  TempDir crashed("storage-compact-fence-crashed");
  Scenario scenario = storage_scenario();
  scenario.admissions.records.back().committed_capacity = 100000;
  scenario.stamp(0);
  GovernorOptions options = storage_options(dir);
  options.max_journal_bytes = 4096;
  options.journal_compaction_records = 2;
  options.save_state_every_decisions = 1000000;
  Governor governor;
  REQUIRE(governor.open(options, scenario.policy).ok());
  REQUIRE(install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
  REQUIRE(decision.fenced);
  // A domain without evidence is evaluated until the journal was compacted.
  for (int i = 0; i < 40; ++i) REQUIRE(evaluate_domain_once(governor, 2, decision).ok());
  REQUIRE(governor.stats().journal_compactions > 0);
  copy_store(dir, crashed);
  Governor restarted;
  options.state_directory = crashed.path();
  REQUIRE(restarted.open(options, OversubscriptionPolicy{}).ok());
  DomainRuntimeState state;
  CHECK(restarted.domain_state(OversubscriptionDomainId(1), state).ok());
  CHECK(state.fenced);
  CHECK_EQ(state.sticky_outcome, Outcome::EmergencyReduction);
  CHECK(restarted.close().ok());
  CHECK(governor.close().ok());
}

TEST(contract_storage_compaction_keeps_the_newest_records) {
  TempDir dir("storage-compact-newest");
  StoreOptions options = plain_store(dir);
  options.max_journal_bytes = 4096;
  Store store;
  REQUIRE(store.open(options).ok());
  std::vector<AuditRecord> records;
  for (u64 id = 1; id <= 50; ++id) records.push_back(audit_record(id));
  REQUIRE(store.compact_journal(records, 50).ok());
  CHECK(file_size(dir.file("journal.bin")) <= options.max_journal_bytes);
  // Compaction exists so that the next append succeeds.
  CHECK(store.append_audit(audit_record(51)).ok());
  std::vector<AuditRecord> loaded;
  LoadReport report;
  REQUIRE(store.load_journal(loaded, report).ok());
  CHECK_EQ(report.outcome, LoadOutcome::Loaded);
  REQUIRE(loaded.size() > 2);
  for (std::size_t i = 0; i < loaded.size(); ++i) {
    CHECK_EQ(loaded[i].id.value(), 51 - (loaded.size() - 1 - i));
  }
}

TEST(contract_storage_small_journal_bounds_do_not_stop_decisions) {
  const Scenario scenario = storage_scenario();
  for (const bool bound_records : {true, false}) {
    TempDir dir("storage-small-bounds");
    GovernorOptions options = storage_options(dir);
    if (bound_records) {
      options.max_journal_records = 4;
    } else {
      options.max_journal_bytes = 4096;
    }
    Governor governor;
    REQUIRE(governor.open(options, scenario.policy).ok());
    REQUIRE(install_scenario(governor, scenario).ok());
    for (int i = 0; i < 40; ++i) {
      Decision decision;
      REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
    }
    REQUIRE(governor.close().ok());
    Governor restarted;
    REQUIRE(restarted.open(options, OversubscriptionPolicy{}).ok());
    DomainRuntimeState state;
    REQUIRE(restarted.domain_state(OversubscriptionDomainId(1), state).ok());
    CHECK_EQ(state.last_decision.value(), u64{40});
    CHECK(restarted.close().ok());
  }
}

// "later appends can never sit behind unreadable bytes": an append that failed
// half way leaves its first bytes in the file while the store stays open.
TEST(contract_storage_failed_append_does_not_hide_later_records) {
  TempDir dir("storage-failed-append");
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  REQUIRE(store.append_audit(audit_record(1)).ok());
  std::vector<u8> frame;
  REQUIRE(read_file_bounded(dir.file("journal.bin"), 1 << 20, frame).ok());
  frame.resize(frame.size() / 2);
  REQUIRE(append_file(dir.file("journal.bin"), frame, false).ok());
  REQUIRE(store.append_audit(audit_record(2)).ok());
  REQUIRE(store.append_audit(audit_record(3)).ok());
  store.close();
  Store reopened;
  REQUIRE(reopened.open(plain_store(dir)).ok());
  std::vector<AuditRecord> records;
  LoadReport report;
  REQUIRE(reopened.load_journal(records, report).ok());
  CHECK_EQ(records.size(), std::size_t{3});
  CHECK_EQ(report.discarded_tail_bytes, u64{0});
}

TEST(contract_storage_first_append_recovers_a_torn_tail) {
  TempDir dir("storage-first-append");
  const std::string journal = dir.file("journal.bin");
  {
    Store store;
    REQUIRE(store.open(plain_store(dir)).ok());
    REQUIRE(store.append_audit(audit_record(1)).ok());
    REQUIRE(store.append_audit(audit_record(2)).ok());
  }
  truncate_file(journal, file_size(journal) - 9);
  {
    Store store;
    REQUIRE(store.open(plain_store(dir)).ok());
    REQUIRE(store.append_audit(audit_record(3)).ok());
  }
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  std::vector<AuditRecord> records;
  LoadReport report;
  REQUIRE(store.load_journal(records, report).ok());
  REQUIRE(records.size() == 2);
  CHECK_EQ(records[0].id.value(), u64{1});
  CHECK_EQ(records[1].id.value(), u64{3});
}

TEST(contract_storage_recovery_reports_the_recovered_bytes) {
  TempDir dir("storage-recovered-bytes");
  const std::string journal = dir.file("journal.bin");
  {
    Store store;
    REQUIRE(store.open(plain_store(dir)).ok());
    REQUIRE(store.append_audit(audit_record(1)).ok());
    REQUIRE(store.append_audit(audit_record(2)).ok());
  }
  truncate_file(journal, file_size(journal) - 9);
  const u64 torn = file_size(journal);
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  std::vector<AuditRecord> records;
  LoadReport report;
  REQUIRE(store.load_journal(records, report).ok());
  CHECK_EQ(report.outcome, LoadOutcome::Recovered);
  CHECK_EQ(report.journal_bytes_recovered, file_size(journal));
  CHECK_EQ(report.journal_bytes_recovered + report.discarded_tail_bytes, torn);
}

// A journal written under a larger record bound is not damaged, and the newest
// records are the last ones to give up.
TEST(contract_storage_lower_record_bound_keeps_the_newest_records) {
  TempDir dir("storage-lower-bound");
  {
    Store store;
    REQUIRE(store.open(plain_store(dir)).ok());
    for (u64 id = 1; id <= 8; ++id) REQUIRE(store.append_audit(audit_record(id)).ok());
  }
  const u64 before = file_size(dir.file("journal.bin"));
  StoreOptions options = plain_store(dir);
  options.max_journal_records = 3;
  Store store;
  REQUIRE(store.open(options).ok());
  std::vector<AuditRecord> records;
  LoadReport report;
  REQUIRE(store.load_journal(records, report).ok());
  CHECK_EQ(report.outcome, LoadOutcome::Loaded);
  REQUIRE(records.size() == 8);
  CHECK_EQ(records.back().id.value(), u64{8});
  CHECK_EQ(file_size(dir.file("journal.bin")), before);
  CHECK_EQ(store.append_audit(audit_record(9)).code, StatusCode::Overflow);
}

TEST(contract_storage_journal_of_a_later_version_is_not_cut_off) {
  TempDir dir("storage-later-journal");
  const std::string journal = dir.file("journal.bin");
  u64 first = 0;
  {
    Store store;
    REQUIRE(store.open(plain_store(dir)).ok());
    REQUIRE(store.append_audit(audit_record(1)).ok());
    first = file_size(journal);
    REQUIRE(store.append_audit(audit_record(2)).ok());
  }
  const u64 before = file_size(journal);
  overwrite_bytes(journal, first + 4, std::vector<u8>{2});   // the version of the second frame
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  std::vector<AuditRecord> records;
  LoadReport report;
  const Status status = store.load_journal(records, report);
  CHECK_EQ(status.code, StatusCode::Unsupported);
  CHECK_EQ(status.reason, ReasonCode::PersistenceVersionUnsupported);
  CHECK_EQ(file_size(journal), before);
}

// "the runtime never silently resets to a fresh state"
TEST(contract_storage_journal_without_a_state_file_is_not_fresh) {
  TempDir dir("storage-lost-state");
  const Scenario scenario = storage_scenario();
  {
    Governor governor;
    REQUIRE(governor.open(storage_options(dir), scenario.policy).ok());
    REQUIRE(install_scenario(governor, scenario).ok());
    Decision decision;
    REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
    REQUIRE(governor.close().ok());
  }
  REQUIRE(remove_file(dir.file("state.bin")).ok());
  Governor governor;
  const Status status = governor.open(storage_options(dir), scenario.policy);
  CHECK_EQ(status.code, StatusCode::CorruptData);
  CHECK(!exists(dir.file("state.bin")));
}

TEST(contract_storage_state_that_cannot_be_loaded_is_not_saved) {
  TempDir dir("storage-unloadable");
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  const DurableState good = durable_state();
  REQUIRE(store.save(good).ok());

  std::vector<DurableState> refused;
  refused.push_back(good);
  refused.back().policy.name.assign(kHardMaxNameLength + 1, 'n');
  refused.push_back(good);
  refused.back().policy.domains[0].name.assign(kHardMaxNameLength + 1, 'n');
  refused.push_back(good);
  refused.back().policy.service_classes[0].name.assign(kHardMaxNameLength + 1, 'n');
  refused.push_back(good);
  for (u64 i = 0; i <= kMaxPublishers; ++i) {
    PublisherRegistration registration;
    registration.publisher = PublisherId(i + 1);
    refused.back().publishers.push_back(registration);
  }
  refused.push_back(good);
  for (u64 i = 0; i <= kMaxDomainsState; ++i) refused.back().domains.push_back(runtime_state(i + 1));
  refused.push_back(good);
  for (u64 i = 0; i <= kMaxEvidenceSlots; ++i) {
    EvidenceSlotState slot;
    slot.domain = OversubscriptionDomainId(i + 1);
    refused.back().evidence.push_back(slot);
  }
  refused.push_back(good);
  refused.back().schema_version = kStateSchemaVersion + 1;

  for (auto& state : refused) {
    compute_policy_digest(state.policy);
    state.policy_digest = state.policy.digest;
    CHECK(!store.save(state).ok());
    // The state saved before is still there.
    DurableState loaded;
    LoadReport report;
    CHECK(store.load(loaded, report).ok());
    CHECK(loaded.policy_digest == good.policy_digest);
  }
}

TEST(contract_storage_undefined_values_are_rejected) {
  std::vector<u8> encoded;
  REQUIRE(serialize_audit_record(audit_record(1), encoded).ok());
  AuditRecord record;
  REQUIRE(deserialize_audit_record(encoded, record).ok());
  // The raw and effective outcome, the reason, the constraint, the two flags.
  const std::size_t audit_offsets[] = {64, 68, 72, 76, 152, 161};
  for (const std::size_t offset : audit_offsets) {
    std::vector<u8> changed = encoded;
    changed[offset] = 0xEE;
    CHECK(!deserialize_audit_record(changed, record).ok());
  }

  DurableState state = durable_state();
  state.domains.push_back(runtime_state(1));
  state.domains.push_back(runtime_state(2));
  std::vector<u8> buffer;
  REQUIRE(serialize_state(state, buffer).ok());
  DurableState decoded;
  REQUIRE(deserialize_state(buffer, decoded).ok());
  // Behind the last domain record stand two counts and three counters.
  const std::size_t second = buffer.size() - 40 - 89;
  std::vector<u8> changed = buffer;
  changed[second + 16] = 0xEE;   // sticky outcome
  CHECK(!deserialize_state(changed, decoded).ok());
  changed = buffer;
  changed[second + 32] = 0xEE;   // fence flag
  CHECK(!deserialize_state(changed, decoded).ok());
  changed = buffer;
  changed[second] = 1;           // the same domain twice
  CHECK(!deserialize_state(changed, decoded).ok());
}

TEST(contract_storage_unlimited_bounds_load_what_they_saved) {
  TempDir dir("storage-unlimited");
  StoreOptions options = plain_store(dir);
  options.max_state_bytes = std::numeric_limits<u64>::max();
  options.max_journal_bytes = std::numeric_limits<u64>::max();
  Store store;
  REQUIRE(store.open(options).ok());
  REQUIRE(store.save(durable_state()).ok());
  REQUIRE(store.append_audit(audit_record(1)).ok());
  DurableState loaded;
  LoadReport report;
  REQUIRE(store.load(loaded, report).ok());
  CHECK_EQ(report.outcome, LoadOutcome::Loaded);
  CHECK_EQ(loaded.decisions_issued, u64{1});
}

// Replaying the journal gives the state the live runtime had.
TEST(contract_storage_replay_equals_the_live_domain_state) {
  TempDir dir("storage-replay-live");
  TempDir crashed("storage-replay-live-crashed");
  const Scenario scenario = storage_scenario();
  Governor governor;
  REQUIRE(governor.open(storage_options(dir), scenario.policy).ok());
  REQUIRE(install_scenario(governor, scenario).ok());
  Decision decision;
  for (int i = 0; i < 3; ++i) REQUIRE(evaluate_domain_once(governor, 1, decision).ok());
  copy_store(dir, crashed);
  DomainRuntimeState live;
  REQUIRE(governor.domain_state(OversubscriptionDomainId(1), live).ok());
  Governor restarted;
  REQUIRE(restarted.open(storage_options(crashed), OversubscriptionPolicy{}).ok());
  DomainRuntimeState replayed;
  REQUIRE(restarted.domain_state(OversubscriptionDomainId(1), replayed).ok());
  CHECK_EQ(replayed.generation.value(), live.generation.value());
  CHECK_EQ(replayed.sticky_outcome, live.sticky_outcome);
  CHECK_EQ(replayed.last_raw_outcome, live.last_raw_outcome);
  CHECK_EQ(replayed.confirmations, live.confirmations);
  CHECK_EQ(replayed.last_escalation_tick, live.last_escalation_tick);
  CHECK_EQ(replayed.fenced, live.fenced);
  CHECK_EQ(replayed.fence_reason, live.fence_reason);
  CHECK_EQ(replayed.fence_epoch.value(), live.fence_epoch.value());
  CHECK_EQ(replayed.last_decision.value(), live.last_decision.value());
  CHECK(replayed.last_decision_digest == live.last_decision_digest);
  CHECK(restarted.close().ok());
  CHECK(governor.close().ok());
}

#if defined(_WIN32)
// A state file that exists but cannot be examined is an error, not a fresh start.
TEST(contract_storage_state_that_cannot_be_examined_is_not_fresh) {
  TempDir dir("storage-unexaminable");
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  REQUIRE(store.save(durable_state()).ok());
  // While a handle to a file that is marked for deletion stays open, every
  // other access to the name is denied.
  const std::wstring path = std::filesystem::path(dir.file("state.bin")).wstring();
  const HANDLE handle = ::CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(handle != INVALID_HANDLE_VALUE);
  FILE_DISPOSITION_INFO disposition{};
  disposition.DeleteFile = TRUE;
  const BOOL marked =
      ::SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
  DurableState loaded;
  LoadReport report;
  const Status status = store.load(loaded, report);
  disposition.DeleteFile = FALSE;
  (void)::SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
  ::CloseHandle(handle);
  REQUIRE(marked != 0);
  CHECK_EQ(status.code, StatusCode::IoError);
}

// A backup or a scan that reads the journal for a moment does not cost a decision.
TEST(contract_storage_append_waits_for_a_reader_to_close) {
  TempDir dir("storage-append-reader");
  Store store;
  REQUIRE(store.open(plain_store(dir)).ok());
  REQUIRE(store.append_audit(audit_record(1)).ok());
  const std::wstring path = std::filesystem::path(dir.file("journal.bin")).wstring();
  const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
  REQUIRE(handle != INVALID_HANDLE_VALUE);
  bool appended = false;
  std::thread writer([&store, &appended] { appended = store.append_audit(audit_record(2)).ok(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  ::CloseHandle(handle);
  writer.join();
  CHECK(appended);
  std::vector<AuditRecord> records;
  LoadReport report;
  REQUIRE(store.load_journal(records, report).ok());
  CHECK_EQ(records.size(), std::size_t{2});
}
#endif
