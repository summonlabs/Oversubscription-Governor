// The promises of the governance runtime and its programs that were once broken:
// publications and failed saves, hysteresis and fences, revalidation, the life of
// the runtime, and the command-line tool and the benchmark.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include "framework.hpp"
#include "oversub/persistence.hpp"
#include "testutil.hpp"

using namespace oversub;
using namespace otest;

namespace {

constexpr OversubscriptionDomainId kDomain{1};

// One resource with 1000 usable units at 2:1 and a guarantee of 100: 500 units of
// contingent demand are within policy, 1900 are at the limit, 1950 require a
// reduction and 3000 are an emergency.
Scenario with_demand(u64 units, u64 tick = 0) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
  scenario.mirror_guarantees();
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, units);
  scenario.stamp(tick);
  return scenario;
}

// Publishes all three snapshots again as the next generations.
Status publish(Governor& governor, Scenario& scenario, u64 units, u64 tick) {
  scenario.admissions.records.back().committed_capacity = units;
  scenario.capacity.generation = CapacitySnapshotGeneration(0);
  scenario.reservations.generation = ReservationSnapshotGeneration(0);
  scenario.admissions.generation = AdmissionSnapshotGeneration(0);
  scenario.stamp(tick);
  Status status = governor.ingest_capacity(scenario.capacity).status;
  if (status.ok()) status = governor.ingest_reservations(scenario.reservations).status;
  if (status.ok()) status = governor.ingest_admissions(scenario.admissions).status;
  return status;
}

void enter_epoch(Scenario& scenario, u64 epoch) {
  scenario.capacity.epoch = FabricEpoch(epoch);
  scenario.reservations.epoch = FabricEpoch(epoch);
  scenario.admissions.epoch = FabricEpoch(epoch);
}

Status decide(Governor& governor, Decision& decision, u64 tick = 0) {
  EvaluationRequest request;
  request.domain = kDomain;
  request.tick = tick;
  return governor.evaluate(request, decision);
}

// A directory in the place of the temporary file makes every state save fail.
class BlockedSaves {
 public:
  explicit BlockedSaves(const std::string& directory)
      : path_(std::filesystem::path(directory) / "state.bin.tmp") {
    std::filesystem::create_directory(path_);
  }
  ~BlockedSaves() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }
  BlockedSaves(const BlockedSaves&) = delete;
  BlockedSaves& operator=(const BlockedSaves&) = delete;

 private:
  std::filesystem::path path_;
};

GovernorOptions options_for(const std::string& directory, u64 save_every = 1) {
  GovernorOptions options;
  options.state_directory = directory;
  options.save_state_every_decisions = save_every;
  options.sync_writes = false;
  return options;
}

DurableState durable_state(const Scenario& scenario) {
  DurableState state;
  state.revision = 1;
  state.incarnation = IncarnationId(1);
  state.epoch = FabricEpoch(1);
  state.policy = scenario.policy;
  compute_policy_digest(state.policy);
  state.policy_generation = state.policy.generation;
  state.policy_digest = state.policy.digest;
  return state;
}

Status save_state(const std::string& directory, const DurableState& state) {
  Store store;
  StoreOptions options;
  options.directory = directory;
  options.sync_writes = false;
  const Status status = store.open(options);
  return status.ok() ? store.save(state) : status;
}

#if defined(OVERSUB_CLI_BINARY) || defined(OVERSUB_BENCH_BINARY)
// Runs a command line in the shell and returns the exit code.
int run_shell(const std::string& command) {
#if defined(_WIN32)
  return std::system(("\"" + command + "\"").c_str());
#else
  const int status = std::system(command.c_str());
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

// The exit code of a program that finds the directory of another run in the
// place where temporary files go. False in `untouched` when it removed that one.
int run_beside(const std::string& program, const std::string& other_run, bool& untouched) {
  otest::TempDir temp("beside");
  const std::filesystem::path other = std::filesystem::path(temp.path()) / other_run;
  std::filesystem::create_directories(other);
  const std::string marker = (other / "marker").string();
  otest::write_text(marker, "another run");
#if defined(_WIN32)
  const std::string place = "set \"TMP=" + temp.path() + "\"&& set \"TEMP=" + temp.path() + "\"&& ";
#else
  const std::string place = "TMPDIR=\"" + temp.path() + "\" ";
#endif
  const int code = run_shell(place + program + " > \"" + temp.file("output.txt") + "\" 2>&1");
  untouched = otest::exists(marker);
  return code;
}
#endif

#if defined(OVERSUB_CLI_BINARY)
int run_cli(const std::string& arguments, std::string* output = nullptr) {
  otest::TempDir dir("cli-output");
  const std::string file = dir.file("output.txt");
  const int code =
      run_shell(std::string("\"") + OVERSUB_CLI_BINARY + "\" " + arguments + " > \"" + file + "\" 2>&1");
  if (output != nullptr) *output = otest::read_text(file);
  return code;
}

std::string quoted(const std::string& text) { return "\"" + text + "\""; }

// A closed store with three decisions.
Status make_store(const std::string& directory) {
  Scenario scenario = with_demand(500);
  Governor governor;
  Status status = governor.open(options_for(directory), scenario.policy);
  if (status.ok()) status = otest::install_scenario(governor, scenario);
  for (int i = 0; i < 3 && status.ok(); ++i) {
    Decision decision;
    status = decide(governor, decision);
  }
  const Status closed = governor.close();
  return status.ok() ? closed : status;
}

bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }
#endif

}  // namespace

// ------------------------------------------------------------ publications --

TEST(contract_governor_failed_first_publication_is_not_a_duplicate) {
  otest::GovernorFixture fixture("first-publication");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  {
    const BlockedSaves blocked(fixture.directory());
    CHECK(!governor.ingest_capacity(scenario.capacity).status.ok());
  }
  u64 capacity = 9;
  u64 reservation = 9;
  u64 admission = 9;
  REQUIRE(governor.evidence_generations(kDomain, capacity, reservation, admission).ok());
  CHECK_EQ(capacity, u64{0});
  const IngestOutcome repeated = governor.ingest_capacity(scenario.capacity);
  CHECK(repeated.status.ok());
  CHECK(!repeated.duplicate);
  CHECK_EQ(repeated.generation, u64{1});
  REQUIRE(governor.ingest_reservations(scenario.reservations).status.ok());
  REQUIRE(governor.ingest_admissions(scenario.admissions).status.ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
}

TEST(contract_governor_failed_publication_keeps_the_earlier_evidence) {
  otest::GovernorFixture fixture("later-publication");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  {
    const BlockedSaves blocked(fixture.directory());
    CHECK(!publish(governor, scenario, 600, 0).ok());
  }
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
  CHECK_EQ(decision.evaluation.authority.capacity_generation.value(), u64{1});
}

TEST(contract_governor_refused_publication_leaves_no_slot) {
  otest::GovernorFixture fixture("no-trace");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  REQUIRE(governor.ingest_admissions(scenario.admissions).status.ok());
  // Its sequence is behind the one of the admissions.
  CHECK_EQ(governor.ingest_capacity(scenario.capacity).status.code, StatusCode::Stale);
  REQUIRE(governor.close().ok());
  Store store;
  StoreOptions options;
  options.directory = fixture.directory();
  REQUIRE(store.open(options).ok());
  DurableState state;
  LoadReport report;
  REQUIRE(store.load(state, report).ok());
  CHECK_EQ(state.evidence.size(), std::size_t{1});
}

TEST(contract_governor_earlier_evidence_id_with_other_content_conflicts) {
  otest::GovernorFixture fixture("evidence-id");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  const CapacitySnapshot first = scenario.capacity;
  REQUIRE(publish(governor, scenario, 500, 1).ok());
  // The id of the first publication returns with other content.
  CapacitySnapshot reused = scenario.capacity;
  reused.provenance.evidence_id = first.provenance.evidence_id;
  reused.provenance.sequence = scenario.sequence + 1;
  reused.resources[0].usable_capacity = 900;
  reused.provenance.payload_digest = capacity_snapshot_digest(reused);
  CHECK_EQ(governor.ingest_capacity(reused).status.code, StatusCode::Conflict);
  // The first publication itself, delivered again, changes nothing.
  const IngestOutcome again = governor.ingest_capacity(first);
  CHECK(again.status.ok());
  CHECK(again.duplicate);
  CHECK_EQ(again.generation, u64{1});
  u64 capacity = 0;
  u64 reservation = 0;
  u64 admission = 0;
  REQUIRE(governor.evidence_generations(kDomain, capacity, reservation, admission).ok());
  CHECK_EQ(capacity, u64{2});
}

TEST(contract_governor_evidence_of_a_foreign_provenance_epoch_is_stale) {
  otest::GovernorFixture fixture("provenance-epoch");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  scenario.capacity.provenance.epoch = FabricEpoch(7);
  const IngestOutcome outcome = governor.ingest_capacity(scenario.capacity);
  CHECK_EQ(outcome.status.code, StatusCode::Stale);
  CHECK_EQ(outcome.status.reason, ReasonCode::EpochMismatch);
}

TEST(contract_governor_evidence_table_stays_loadable) {
  otest::TempDir dir("full-slots");
  Scenario scenario = with_demand(500);
  DurableState state = durable_state(scenario);
  for (u64 i = 0; i < kMaxEvidenceSlots; ++i) {
    EvidenceSlotState slot;
    slot.domain = OversubscriptionDomainId(1000 + i);
    slot.generation = 1;
    state.evidence.push_back(slot);
  }
  REQUIRE(save_state(dir.path(), state).ok());
  {
    Governor governor;
    REQUIRE(governor.open(options_for(dir.path()), OversubscriptionPolicy{}).ok());
    REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
    CHECK_EQ(governor.ingest_capacity(scenario.capacity).status.code, StatusCode::OutOfRange);
    CHECK(governor.close().ok());
  }
  Governor reopened;
  CHECK(reopened.open(options_for(dir.path()), OversubscriptionPolicy{}).ok());
}

// -------------------------------------------------------------- publishers --

TEST(contract_governor_publisher_starts_anew_after_an_epoch_advance) {
  otest::GovernorFixture fixture("epoch-ids");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  REQUIRE(governor.advance_epoch(FabricEpoch(2)).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(2), 0).ok());
  // Sequence and ids begin again where the first publications did, as those of a
  // reconnecting worker do.
  scenario.sequence = scenario.capacity.provenance.sequence - 1;
  enter_epoch(scenario, 2);
  const Status published = publish(governor, scenario, 500, 0);
  CHECK_EQ(published.to_string(), std::string("Ok"));
}

TEST(contract_governor_fenced_publisher_cannot_lift_its_fence) {
  otest::GovernorFixture fixture("operator-fence");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  REQUIRE(governor.fence_publisher(PublisherId(1), ReasonCode::PublisherFenced).ok());
  CHECK_EQ(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).code,
           StatusCode::Fenced);
  CHECK_EQ(publish(governor, scenario, 500, 0).code, StatusCode::Fenced);
  // The operator lifts it.
  CHECK(governor.adopt_incarnation(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  CHECK(publish(governor, scenario, 500, 0).ok());
}

TEST(contract_governor_readopted_publisher_cannot_replay) {
  otest::GovernorFixture fixture("readopt");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  REQUIRE(governor.fence_publisher(PublisherId(1), ReasonCode::PublisherFenced).ok());
  REQUIRE(governor.adopt_incarnation(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  CapacitySnapshot delayed = scenario.capacity;
  delayed.generation = CapacitySnapshotGeneration(0);
  delayed.provenance.sequence = 2;
  delayed.provenance.evidence_id = EvidenceId(77);
  delayed.provenance.payload_digest = capacity_snapshot_digest(delayed);
  const IngestOutcome outcome = governor.ingest_capacity(delayed);
  CHECK_EQ(outcome.status.reason, ReasonCode::PublisherSequenceReplayed);
}

TEST(contract_governor_evidence_of_a_replaced_incarnation_grants_nothing) {
  otest::GovernorFixture fixture("replaced");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decision.new_oversubscription_authorized);
  REQUIRE(governor.adopt_incarnation(PublisherId(1), IncarnationId(2), FabricEpoch(1), 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::Unknown);
  CHECK(!decision.new_oversubscription_authorized);
  scenario.incarnation = IncarnationId(2);
  REQUIRE(publish(governor, scenario, 500, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK(decision.new_oversubscription_authorized);
}

// ------------------------------------------------------------ failed saves --

TEST(contract_governor_failed_epoch_advance_is_taken_back) {
  otest::GovernorFixture fixture("failed-epoch");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  {
    const BlockedSaves blocked(fixture.directory());
    CHECK(!governor.advance_epoch(FabricEpoch(2)).ok());
  }
  CHECK_EQ(governor.epoch().value(), u64{1});
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  CHECK(decision.new_oversubscription_authorized);
  CHECK(governor.advance_epoch(FabricEpoch(2)).ok());
  CHECK_EQ(governor.epoch().value(), u64{2});
  CHECK_EQ(governor.stats().epoch_advances, u64{1});
}

TEST(contract_governor_failed_policy_install_is_taken_back) {
  otest::GovernorFixture fixture("failed-policy");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Scenario changed = scenario;
  changed.domain().configured_ratio = Ratio{3, 2};
  {
    const BlockedSaves blocked(fixture.directory());
    CHECK(!governor.install_policy(changed.policy, 0).ok());
    CHECK_EQ(governor.policy_generation().value(), u64{1});
    // Repeating it is a new attempt, not an idempotent success.
    CHECK(!governor.install_policy(changed.policy, 0).ok());
  }
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  CHECK(decision.new_oversubscription_authorized);
  CHECK(governor.install_policy(changed.policy, 0).ok());
  CHECK_EQ(governor.policy_generation().value(), u64{2});
}

TEST(contract_governor_failed_publisher_changes_are_taken_back) {
  otest::GovernorFixture fixture("failed-publisher");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  {
    const BlockedSaves blocked(fixture.directory());
    CHECK(!governor.register_publisher(PublisherId(9), IncarnationId(1), FabricEpoch(1), 0).ok());
    CHECK(!governor.register_publisher(PublisherId(9), IncarnationId(1), FabricEpoch(1), 0).ok());
    CHECK(!governor.adopt_incarnation(PublisherId(1), IncarnationId(2), FabricEpoch(1), 0).ok());
    CHECK(!governor.fence_publisher(PublisherId(1), ReasonCode::PublisherFenced).ok());
  }
  u64 sequence = 0;
  CHECK_EQ(governor.publisher_sequence(PublisherId(9), sequence).code, StatusCode::NotFound);
  CHECK(publish(governor, scenario, 500, 0).ok());
}

TEST(contract_governor_journaled_decision_is_never_reported_as_failed) {
  otest::GovernorFixture fixture("journaled");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  std::vector<AuditRecord> history;
  Decision decision;
  {
    const BlockedSaves blocked(fixture.directory());
    const Status first = decide(governor, decision);
    REQUIRE(governor.history(history, 10).ok());
    CHECK_EQ(history.size(), first.ok() ? std::size_t{1} : std::size_t{0});
    // The state file may lag by one decision here, so a second one has to wait.
    CHECK(!decide(governor, decision).ok());
    REQUIRE(governor.history(history, 10).ok());
    CHECK_EQ(history.size(), std::size_t{1});
  }
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.id.value(), u64{2});
}

TEST(contract_governor_refused_operations_do_not_move_time) {
  otest::GovernorFixture fixture("time");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  CHECK(!governor.register_publisher(PublisherId(1), IncarnationId(2), FabricEpoch(1), 500).ok());
  CHECK_EQ(governor.tick(), u64{0});
  CHECK(!governor.adopt_incarnation(PublisherId(8), IncarnationId(2), FabricEpoch(1), 500).ok());
  CHECK_EQ(governor.tick(), u64{0});
  // A directory in the place of the journal: the decision cannot be recorded.
  REQUIRE(std::filesystem::create_directory(fixture.file("journal.bin")));
  Decision decision;
  CHECK(!decide(governor, decision, 500).ok());
  CHECK_EQ(governor.tick(), u64{0});
  REQUIRE(std::filesystem::remove(fixture.file("journal.bin")));
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
}

// ------------------------------------------------- policies and identities --

TEST(contract_governor_policy_with_a_foreign_digest_is_refused) {
  otest::GovernorFixture fixture("digest");
  Scenario scenario = with_demand(500);
  REQUIRE(fixture.open(scenario.policy).ok());
  OversubscriptionPolicy altered = scenario.policy;
  compute_policy_digest(altered);
  altered.domains[0].configured_ratio = Ratio{3, 1};
  const Status installed = fixture.governor().install_policy(altered, 0);
  CHECK_EQ(installed.reason, ReasonCode::PolicyDigestMismatch);
  CHECK_EQ(fixture.governor().policy_generation().value(), u64{1});
  otest::TempDir dir("digest-open");
  Governor second;
  CHECK_EQ(second.open(options_for(dir.path()), altered).reason, ReasonCode::PolicyDigestMismatch);
  compute_policy_digest(altered);
  CHECK(fixture.governor().install_policy(altered, 0).ok());
}

TEST(contract_governor_domain_generation_never_falls) {
  otest::GovernorFixture fixture("generation-end");
  Scenario scenario = with_demand(500);
  scenario.domain().generation = DomainGeneration(UINT64_MAX);
  REQUIRE(fixture.open(scenario.policy).ok());
  Scenario changed = scenario;
  changed.domain().generation = DomainGeneration(1);
  changed.domain().configured_ratio = Ratio{3, 2};
  CHECK_EQ(fixture.governor().install_policy(changed.policy, 0).code, StatusCode::Overflow);
  CHECK_EQ(fixture.governor().policy().domains[0].generation.value(), UINT64_MAX);
}

TEST(contract_governor_decision_ids_end_with_an_overflow) {
  otest::TempDir dir("last-decision");
  DurableState state = durable_state(with_demand(500));
  state.decisions_issued = UINT64_MAX;
  REQUIRE(save_state(dir.path(), state).ok());
  Governor governor;
  REQUIRE(governor.open(options_for(dir.path()), OversubscriptionPolicy{}).ok());
  Decision decision;
  CHECK_EQ(decide(governor, decision).code, StatusCode::Overflow);
}

TEST(contract_governor_foreign_domains_do_not_fill_the_domain_table) {
  otest::GovernorFixture fixture("foreign-domains");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy, 0, 1000000).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  for (u64 i = 0; i < kMaxDomainsState; ++i) {
    EvaluationRequest foreign;
    foreign.domain = OversubscriptionDomainId(1000 + i);
    REQUIRE(governor.evaluate(foreign, decision).ok());
  }
  const Status status = decide(governor, decision);
  CHECK_EQ(status.to_string(), std::string("Ok"));
  CHECK(decision.new_oversubscription_authorized);
}

// --------------------------------------------------- hysteresis and fences --

TEST(contract_governor_emergency_is_not_lowered_without_confirmations) {
  otest::GovernorFixture fixture("emergency-reduction");
  Scenario scenario = with_demand(3000);
  scenario.policy.hysteresis.deescalation_confirmations = 2;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decision.effective_outcome == Outcome::EmergencyReduction);
  REQUIRE(publish(governor, scenario, 1950, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.raw_outcome, Outcome::ReductionRequired);
  CHECK_EQ(decision.effective_outcome, Outcome::EmergencyReduction);
  CHECK(decision.fenced);
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::ReductionRequired);
  CHECK(!decision.fenced);
}

TEST(contract_governor_at_limit_announcements_do_not_confirm_a_relaxation) {
  otest::GovernorFixture fixture("at-limit-count");
  Scenario scenario = with_demand(1900);
  scenario.policy.hysteresis.deescalation_confirmations = 3;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  for (int i = 0; i < 3; ++i) {
    REQUIRE(decide(governor, decision).ok());
    CHECK_EQ(decision.effective_outcome, Outcome::AtLimit);
  }
  REQUIRE(publish(governor, scenario, 500, 0).ok());
  for (int i = 0; i < 2; ++i) {
    REQUIRE(decide(governor, decision).ok());
    CHECK_EQ(decision.effective_outcome, Outcome::AtLimit);
    CHECK(!decision.new_oversubscription_authorized);
  }
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
}

TEST(contract_governor_cooldown_counts_from_a_first_emergency) {
  otest::GovernorFixture fixture("cooldown-first");
  Scenario scenario = with_demand(3000, 1000);
  scenario.policy.hysteresis.cooldown_ticks = 100;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision, 1000).ok());
  REQUIRE(decision.effective_outcome == Outcome::EmergencyReduction);
  REQUIRE(publish(governor, scenario, 500, 1001).ok());
  REQUIRE(decide(governor, decision, 1001).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::EmergencyReduction);
  REQUIRE(publish(governor, scenario, 500, 1100).ok());
  REQUIRE(decide(governor, decision, 1100).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
}

TEST(contract_governor_cooldown_counts_from_an_emergency_after_unknown) {
  otest::GovernorFixture fixture("cooldown-unknown");
  Scenario scenario = with_demand(500);
  scenario.policy.hysteresis.cooldown_ticks = 100;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  Decision decision;
  REQUIRE(decide(governor, decision, 1000).ok());
  REQUIRE(decision.effective_outcome == Outcome::Unknown);
  REQUIRE(publish(governor, scenario, 3000, 1200).ok());
  REQUIRE(decide(governor, decision, 1200).ok());
  REQUIRE(decision.effective_outcome == Outcome::EmergencyReduction);
  REQUIRE(publish(governor, scenario, 500, 1201).ok());
  REQUIRE(decide(governor, decision, 1201).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::EmergencyReduction);
}

TEST(contract_governor_cooldown_counts_from_at_limit) {
  otest::GovernorFixture fixture("cooldown-limit");
  Scenario scenario = with_demand(500, 1000);
  scenario.policy.hysteresis.cooldown_ticks = 100;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision, 1000).ok());
  REQUIRE(decision.effective_outcome == Outcome::WithinPolicy);
  REQUIRE(publish(governor, scenario, 1900, 1001).ok());
  REQUIRE(decide(governor, decision, 1001).ok());
  REQUIRE(decision.effective_outcome == Outcome::AtLimit);
  REQUIRE(publish(governor, scenario, 500, 1002).ok());
  REQUIRE(decide(governor, decision, 1002).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::AtLimit);
  CHECK(!decision.new_oversubscription_authorized);
}

TEST(contract_governor_domain_at_its_limit_leaves_unknown_and_its_fence) {
  otest::GovernorFixture fixture("limit-known");
  Scenario scenario = with_demand(1900);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(1), 0).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decision.effective_outcome == Outcome::Unknown);
  REQUIRE(publish(governor, scenario, 1900, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::AtLimit);
  REQUIRE(governor.advance_epoch(FabricEpoch(2)).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(2), 0).ok());
  enter_epoch(scenario, 2);
  REQUIRE(publish(governor, scenario, 1900, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::AtLimit);
  CHECK(!decision.fenced);
}

TEST(contract_governor_unconfirmed_limit_survives_a_crash) {
  otest::TempDir dir("limit-crash");
  otest::TempDir after("limit-after-crash");
  Scenario scenario = with_demand(500);
  scenario.policy.hysteresis.escalation_confirmations = 2;
  scenario.policy.hysteresis.deescalation_confirmations = 3;
  Governor governor;
  REQUIRE(governor.open(options_for(dir.path(), 1000), scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(publish(governor, scenario, 1900, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decision.raw_outcome == Outcome::AtLimit);
  // What a crash leaves behind here: the journal is ahead of the state file.
  std::filesystem::copy_file(dir.file("state.bin"), after.file("state.bin"));
  std::filesystem::copy_file(dir.file("journal.bin"), after.file("journal.bin"));
  Decision live;
  REQUIRE(publish(governor, scenario, 500, 0).ok());
  REQUIRE(decide(governor, live).ok());
  Governor restarted;
  REQUIRE(restarted.open(options_for(after.path()), OversubscriptionPolicy{}).ok());
  REQUIRE(publish(restarted, scenario, 500, 0).ok());
  Decision rebuilt;
  REQUIRE(decide(restarted, rebuilt).ok());
  CHECK_EQ(live.effective_outcome, Outcome::AtLimit);
  CHECK_EQ(rebuilt.effective_outcome, live.effective_outcome);
  CHECK(!rebuilt.new_oversubscription_authorized);
}

TEST(contract_governor_epoch_advance_fences_domains_never_evaluated) {
  otest::GovernorFixture fixture("epoch-unevaluated");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  REQUIRE(governor.advance_epoch(FabricEpoch(2)).ok());
  DomainRuntimeState state;
  CHECK(governor.domain_state(kDomain, state).ok());
  CHECK(state.fenced);
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  CHECK(decision.fenced);
}

TEST(contract_governor_epoch_advance_discards_confirmations) {
  otest::GovernorFixture fixture("epoch-confirmations");
  Scenario scenario = with_demand(3000);
  scenario.policy.hysteresis.deescalation_confirmations = 3;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(publish(governor, scenario, 500, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(governor.advance_epoch(FabricEpoch(2)).ok());
  REQUIRE(governor.register_publisher(PublisherId(1), IncarnationId(1), FabricEpoch(2), 0).ok());
  enter_epoch(scenario, 2);
  REQUIRE(publish(governor, scenario, 500, 0).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::Stale);
  CHECK(decision.fenced);
  REQUIRE(decide(governor, decision).ok());
  REQUIRE(decide(governor, decision).ok());
  CHECK_EQ(decision.effective_outcome, Outcome::WithinPolicy);
  CHECK(!decision.fenced);
}

// ------------------------------------------------ revalidation, explaining --

TEST(contract_governor_revalidation_ends_with_the_freshness_budget) {
  otest::GovernorFixture fixture("reval-age");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  RevalidationReport report;
  REQUIRE(governor.advance_tick(10).ok());
  REQUIRE(governor.revalidate(decision, report).ok());
  CHECK(report.valid);
  REQUIRE(governor.advance_tick(1).ok());
  REQUIRE(governor.revalidate(decision, report).ok());
  CHECK(!report.valid);
  CHECK_EQ(report.reason, ReasonCode::DecisionStale);
}

TEST(contract_governor_revalidation_checks_the_whole_vector) {
  otest::GovernorFixture fixture("reval-vector");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  RevalidationReport report;
  REQUIRE(governor.revalidate(decision, report).ok());
  REQUIRE(report.valid);
  Decision altered = decision;
  altered.evaluation.authority.resource_set_fold ^= 1;
  REQUIRE(governor.revalidate(altered, report).ok());
  CHECK(!report.valid);
  altered = decision;
  altered.evaluation.authority.input_digest = sha256(std::string("other evidence"));
  REQUIRE(governor.revalidate(altered, report).ok());
  CHECK(!report.valid);
  altered = decision;
  altered.decision_digest = sha256(std::string("other decision"));
  REQUIRE(governor.revalidate(altered, report).ok());
  CHECK(!report.valid);
  altered = decision;
  altered.evaluation.authority.risk_budget = RiskBudgetId(5);
  REQUIRE(governor.revalidate(altered, report).ok());
  CHECK(!report.valid);
}

TEST(contract_governor_explanation_stays_within_its_bounds) {
  otest::GovernorFixture fixture("explain");
  Scenario scenario = with_demand(500);
  scenario.policy.limits.max_explanation_bytes = 700;
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  Decision decision;
  REQUIRE(decide(governor, decision).ok());
  ExplainOptions options;
  options.max_lines = 6;
  options.max_bytes = 512;
  std::string text;
  REQUIRE(governor.explain(decision, options, text).ok());
  CHECK(text.size() <= options.max_bytes);
  CHECK(std::count(text.begin(), text.end(), '\n') <= 6);
  CHECK(text.find(decision.decision_digest.to_hex()) != std::string::npos);
  options.max_lines = 1;
  REQUIRE(governor.explain(decision, options, text).ok());
  CHECK_EQ(std::count(text.begin(), text.end(), '\n'), std::ptrdiff_t{1});
  // The bound of the policy holds as well.
  REQUIRE(governor.explain(decision, ExplainOptions{}, text).ok());
  CHECK(text.size() <= std::size_t{700});
}

// ------------------------------------------------------- life of the runtime --

TEST(contract_governor_confirmed_cancellation_never_meets_a_decision) {
  otest::GovernorFixture fixture("cancel-late");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy, 1).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  const std::string journal = fixture.file("journal.bin");
  // While the state file is open here it cannot be replaced (on Windows), which
  // holds the evaluation behind its completion boundary.
  std::ifstream reader(fixture.file("state.bin"), std::ios::binary);
  REQUIRE(reader.is_open());
  std::shared_ptr<EvaluationJob> job;
  EvaluationRequest request;
  request.domain = kDomain;
  REQUIRE(governor.submit(request, job).ok());
  while (!std::filesystem::exists(journal) || otest::file_size(journal) == 0) std::this_thread::yield();
  const bool confirmed = job->cancel();
  reader.close();
  Decision decision;
  const Status status = job->get(decision);
  CHECK(!confirmed);
  CHECK(!job->cancelled());
  CHECK(status.ok());
}

TEST(contract_governor_concurrent_shutdown_is_safe) {
  otest::GovernorFixture fixture("shutdown-twice");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy, 2).ok());
  REQUIRE(otest::install_scenario(governor, scenario).ok());
  const std::string journal = fixture.file("journal.bin");
  // The worker is held in its evaluation, so that every caller has to wait for it.
  std::ifstream reader(fixture.file("state.bin"), std::ios::binary);
  REQUIRE(reader.is_open());
  std::shared_ptr<EvaluationJob> job;
  EvaluationRequest request;
  request.domain = kDomain;
  REQUIRE(governor.submit(request, job).ok());
  while (!std::filesystem::exists(journal) || otest::file_size(journal) == 0) std::this_thread::yield();
  std::atomic<int> started{0};
  std::atomic<int> refused{0};
  std::vector<std::thread> callers;
  for (int i = 0; i < 4; ++i) {
    callers.emplace_back([&] {
      started.fetch_add(1);
      if (!governor.shutdown().ok()) refused.fetch_add(1);
    });
  }
  while (started.load() != 4) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  reader.close();
  for (auto& caller : callers) caller.join();
  CHECK_EQ(refused.load(), 0);
  Decision decision;
  CHECK(job->get(decision).ok());
  CHECK(governor.close().ok());
}

TEST(contract_governor_reopened_runtime_accepts_work) {
  otest::GovernorFixture fixture("reopened");
  Scenario scenario = with_demand(500);
  Governor& governor = fixture.governor();
  REQUIRE(fixture.open(scenario.policy, 2).ok());
  REQUIRE(governor.close().ok());
  REQUIRE(fixture.reopen(OversubscriptionPolicy{}, 2).ok());
  std::shared_ptr<EvaluationJob> job;
  EvaluationRequest request;
  request.domain = kDomain;
  const Status submitted = governor.submit(request, job);
  CHECK_EQ(submitted.to_string(), std::string("Ok"));
  REQUIRE(submitted.ok());
  Decision decision;
  CHECK(job->get(decision).ok());
  CHECK(governor.close().ok());
}

// ---------------------------------------------------------------- programs --

#if defined(OVERSUB_CLI_BINARY)
TEST(contract_governor_cli_inspection_changes_nothing) {
  otest::TempDir dir("cli-inspect");
  REQUIRE(make_store(dir.path()).ok());
  {
    // The rest of an append that was interrupted.
    std::ofstream torn(dir.file("journal.bin"), std::ios::binary | std::ios::app);
    torn << "OSJ1 torn";
  }
  const std::string state = otest::read_text(dir.file("state.bin"));
  const std::string journal = otest::read_text(dir.file("journal.bin"));
  std::string output;
  CHECK_EQ(run_cli("validate-state --dir " + quoted(dir.path()), &output), 0);
  CHECK(contains(output, "outcome=RECOVERED"));
  CHECK(contains(output, "discarded_tail_bytes=9"));
  CHECK_EQ(run_cli("history --dir " + quoted(dir.path()) + " --limit 2", &output), 0);
  CHECK(contains(output, "audit records: 2"));
  CHECK(contains(output, "id=3 "));
  CHECK_EQ(run_cli("replay --dir " + quoted(dir.path()), &output), 0);
  CHECK(contains(output, "discarded_tail_bytes=9"));
  CHECK(contains(output, "durable state: true"));
  CHECK(otest::read_text(dir.file("state.bin")) == state);
  CHECK(otest::read_text(dir.file("journal.bin")) == journal);
  std::size_t entries = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir.path())) entries += entry.exists() ? 1 : 0;
  CHECK_EQ(entries, std::size_t{2});
}

TEST(contract_governor_cli_reports_a_missing_store) {
  otest::TempDir dir("cli-missing");
  const std::string missing = dir.file("no-store");
  for (const std::string command : {"validate-state", "history", "replay"}) {
    CHECK(run_cli(command + " --dir " + quoted(missing)) != 0);
    CHECK(!std::filesystem::exists(missing));
  }
}

TEST(contract_governor_cli_replay_finds_a_lost_record) {
  otest::TempDir dir("cli-replay");
  REQUIRE(make_store(dir.path()).ok());
  otest::truncate_file(dir.file("journal.bin"), otest::file_size(dir.file("journal.bin")) - 17);
  std::string output;
  CHECK_EQ(run_cli("replay --dir " + quoted(dir.path()), &output), 3);
  CHECK(contains(output, "durable state: false"));
}

TEST(contract_governor_cli_refuses_repeated_and_foreign_options) {
  otest::TempDir dir("cli-options");
  REQUIRE(make_store(dir.path()).ok());
  const std::string store = quoted(dir.path());
  CHECK_EQ(run_cli("validate-state --dir " + store + " --state-dir " + store), 2);
  CHECK_EQ(run_cli("history --dir " + store + " --limit 1 --limit 2"), 2);
  CHECK_EQ(run_cli("history --dir " + store + " --ratio 2:1"), 2);
  CHECK_EQ(run_cli("version --domains 2"), 2);
  CHECK_EQ(run_cli("evaluate --limit 2"), 2);
  CHECK_EQ(run_cli("history --dir " + store + " --limit 1"), 0);
}

TEST(contract_governor_cli_evaluates_every_domain) {
  std::string output;
  CHECK_EQ(run_cli("evaluate --domains 3", &output), 0);
  CHECK(!contains(output, "UNKNOWN"));
}

TEST(contract_governor_cli_evaluation_keeps_to_its_own_directory) {
  bool untouched = false;
  CHECK_EQ(run_beside(quoted(OVERSUB_CLI_BINARY) + " evaluate", "oversub-cli-evaluate", untouched), 0);
  CHECK(untouched);
}

TEST(contract_governor_cli_reports_output_that_cannot_be_written) {
  otest::TempDir dir("cli-unwritable");
  otest::write_text(dir.file("input.txt"), "read only");
  // Standard output is a file that is open for reading.
  const std::string command = quoted(OVERSUB_CLI_BINARY) + " version 1< " + quoted(dir.file("input.txt"));
  CHECK_EQ(run_shell(command), 1);
}
#endif

#if defined(OVERSUB_BENCH_BINARY)
TEST(contract_governor_benchmark_keeps_to_its_own_directory) {
  bool untouched = false;
  const std::string program = std::string("\"") + OVERSUB_BENCH_BINARY + "\" --quick";
  CHECK_EQ(run_beside(program, "oversub-bench-state", untouched), 0);
  CHECK(untouched);
}
#endif
