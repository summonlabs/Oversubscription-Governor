// The transport, the coordinator, the publisher client, and the process helper:
// one case for each documented promise that was once broken. Without the
// distributed tool (OVERSUB_BUILD_DIST=OFF) there is nothing to test here.
#if defined(OVERSUB_DIST_BINARY)
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

#include "coordinator.hpp"
#include "framework.hpp"
#include "oversub/process.hpp"
#include "oversub/synth.hpp"
#include "proto_test_util.hpp"
#include "testutil.hpp"
#include "worker.hpp"

using namespace oversub;
using namespace oversub::dist;
using namespace otest;

namespace {

using std::chrono::milliseconds;

constexpr const char* kChildCase = "contract_network_child_role";

std::vector<std::string> own_arguments() {
  std::vector<std::string> out;
#if defined(_WIN32)
  for (int i = 0; i < __argc; ++i) out.emplace_back(__argv[i]);
#else
  std::ifstream in("/proc/self/cmdline", std::ios::binary);
  std::string one;
  while (std::getline(in, one, '\0')) out.push_back(one);
#endif
  return out;
}

// A child that is ended with the case, whatever the case returns.
struct Child {
  ChildProcess process;
  Child() = default;
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;
  ~Child() {
    if (!process.valid()) return;
    (void)process.terminate();
    u32 code = 0;
    (void)process.wait(code);
  }
};

SynthesizedPopulation small_population(u32 resources = 1, u32 breakdown = 32) {
  SynthConfig config;
  config.domains = 1;
  config.resources_per_domain = resources;
  config.capacity_per_resource = 10000;
  SynthesizedPopulation population = synthesize(config);
  population.policy.limits.max_resource_breakdown = breakdown;
  compute_policy_digest(population.policy);
  return population;
}

WorkerOptions as_publisher(u16 port, u64 publisher, u64 incarnation = 1) {
  WorkerOptions options;
  options.port = port;
  options.publisher = PublisherId(publisher);
  options.incarnation = IncarnationId(incarnation);
  options.domain = OversubscriptionDomainId(1);
  return options;
}

CoordinatorOptions serving(const TempDir& dir) {
  CoordinatorOptions options;
  options.governor.state_directory = dir.path();
  options.governor.sync_writes = false;
  return options;
}

bool publish_all(WorkerClient& client, SynthesizedPopulation population) {
  PublishAck ack;
  population.capacity.generation = CapacitySnapshotGeneration(0);
  population.reservations.generation = ReservationSnapshotGeneration(0);
  population.admissions.generation = AdmissionSnapshotGeneration(0);
  return client.publish_capacity(population.capacity, ack).ok() && ack.code == StatusCode::Ok &&
         client.publish_reservations(population.reservations, ack).ok() && ack.code == StatusCode::Ok &&
         client.publish_admissions(population.admissions, ack).ok() && ack.code == StatusCode::Ok;
}

// A peer that speaks the protocol frame by frame.
struct RawPeer {
  FramedConnection connection;
  u32 type{0};
  std::vector<u8> answer;

  bool connect(u16 port) {
    Socket socket;
    if (!tcp_connect("127.0.0.1", port, socket).ok()) return false;
    connection = FramedConnection(std::move(socket));
    return true;
  }
  bool send(MessageType message, const std::vector<u8>& payload) {
    return connection.send_frame(static_cast<u32>(message), payload).ok();
  }
  bool receive() { return connection.recv_frame(type, answer).ok(); }
  bool greet(u16 port, u64 publisher, u64 incarnation = 1, u64 tick = 0) {
    HelloRequest hello;
    hello.publisher = PublisherId(publisher);
    hello.incarnation = IncarnationId(incarnation);
    hello.domain = OversubscriptionDomainId(1);
    hello.tick = tick;
    std::vector<u8> payload;
    encode_hello(hello, payload);
    return connect(port) && send(MessageType::Hello, payload) && receive();
  }
  bool is(MessageType message) const { return type == static_cast<u32>(message); }
  // The reason of the REJECT that was received last; None when it was none.
  ReasonCode rejected() const {
    Status status;
    if (!is(MessageType::Reject) || !decode_status(answer, status)) return ReasonCode::None;
    return status.reason;
  }
};

bool send_bytes(const FramedConnection& connection, const std::vector<u8>& bytes) {
#if defined(_WIN32)
  return ::send(static_cast<SOCKET>(connection.native()), reinterpret_cast<const char*>(bytes.data()),
                static_cast<int>(bytes.size()), 0) == static_cast<int>(bytes.size());
#else
  return ::send(static_cast<int>(connection.native()), bytes.data(), bytes.size(), 0) ==
         static_cast<ssize_t>(bytes.size());
#endif
}

std::vector<u8> frame_header(u32 type, u32 length) {
  ByteWriter w;
  w.u32(type);
  w.u32(length);
  return w.data();
}

// A decision whose digests are right.
Decision honest_decision() {
  Decision decision;
  decision.id = DecisionId(1);
  decision.evaluation.outcome = Outcome::WithinPolicy;
  decision.evaluation.accounting.domain = OversubscriptionDomainId(1);
  decision.evaluation.accounting.contingent_free = 40;
  finalize_evaluation_result(decision.evaluation);
  decision.raw_outcome = Outcome::WithinPolicy;
  decision.effective_outcome = Outcome::WithinPolicy;
  decision.new_oversubscription_authorized = true;
  decision.authorized_increment_units = 40;
  decision.incarnation = IncarnationId(1);
  decision.epoch = FabricEpoch(1);
  decision.decision_digest = decision_digest_of(decision);
  return decision;
}

// Serves one client with fixed answers. The fourth and every later publication is
// refused, and every evaluation returns the given decision.
class ScriptedCoordinator {
 public:
  explicit ScriptedCoordinator(Decision decision) : decision_(std::move(decision)) {
    ready_ = tcp_listen("127.0.0.1", 0, listener_, port_).ok();
    if (ready_) thread_ = std::thread([this] { serve(); });
  }
  ~ScriptedCoordinator() {
    if (!thread_.joinable()) return;
    Socket wake;
    (void)tcp_connect("127.0.0.1", port_, wake);
    wake.reset();
    thread_.join();
  }
  ScriptedCoordinator(const ScriptedCoordinator&) = delete;
  ScriptedCoordinator& operator=(const ScriptedCoordinator&) = delete;
  bool ready() const { return ready_; }
  u16 port() const { return port_; }

 private:
  void serve() {
    Socket socket;
    std::string peer;
    if (!tcp_accept(listener_, socket, peer).ok()) return;
    FramedConnection connection(std::move(socket));
    u32 type = 0;
    u32 published = 0;
    std::vector<u8> request;
    while (connection.recv_frame(type, request).ok()) {
      std::vector<u8> answer;
      MessageType answer_type = MessageType::Reject;
      if (type == static_cast<u32>(MessageType::Hello)) {
        HelloResponse hello;
        hello.epoch = FabricEpoch(1);
        hello.policy_generation = PolicyGeneration(1);
        encode_hello_response(hello, answer);
        answer_type = MessageType::HelloAck;
      } else if (type == static_cast<u32>(MessageType::Publish)) {
        PublishAck ack;
        ack.generation = 1;
        if (++published > 3) {
          ack.code = StatusCode::Stale;
          ack.reason = ReasonCode::PublisherSequenceReplayed;
        }
        encode_publish_ack(ack, answer);
        answer_type = MessageType::PublishAck;
      } else if (type == static_cast<u32>(MessageType::Evaluate)) {
        encode_decision(decision_, answer);
        answer_type = MessageType::DecisionMessage;
      } else if (type == static_cast<u32>(MessageType::Shutdown)) {
        encode_status(Status::success(), answer);
        answer_type = MessageType::ShutdownAck;
      } else {
        return;
      }
      if (!connection.send_frame(static_cast<u32>(answer_type), answer).ok()) return;
    }
  }

  Decision decision_;
  Socket listener_;
  u16 port_{0};
  bool ready_{false};
  std::thread thread_;
};

}  // namespace

// Not a case of its own: other cases start this program again in this role.
//   echo FILE ARG...   writes every further argument into FILE
//   wait FILE          lives until FILE exists
TEST(contract_network_child_role) {
  const std::vector<std::string> arguments = own_arguments();
  if (arguments.size() < 4 || arguments[1] != kChildCase) return;
  if (arguments[2] == "echo") {
    std::string text;
    for (std::size_t i = 4; i < arguments.size(); ++i) text += "<" + arguments[i] + ">\n";
    write_text(arguments[3], text);
  } else if (arguments[2] == "wait") {
    while (!exists(arguments[3])) std::this_thread::sleep_for(milliseconds(20));
  }
}

TEST(contract_network_child_receives_every_argument_unchanged) {
  TempDir dir("arguments");
  std::string self;
  REQUIRE(current_executable_path(self).ok());
  const std::vector<std::string> sent = {"", "two words", "C:\\data\\", "C:\\my data\\", "say \"hi\"",
                                         "a\\\\\"b", "\\", "tab\tstop", "plain"};
  ProcessSpec spec;
  spec.executable = self;
  spec.arguments = {kChildCase, "echo", dir.file("echo.txt")};
  std::string expected;
  for (const auto& argument : sent) {
    spec.arguments.push_back(argument);
    expected += "<" + argument + ">\n";
  }
  Child child;
  REQUIRE(child.process.spawn(spec).ok());
  u32 code = 1;
  REQUIRE(child.process.wait(code).ok());
  CHECK_EQ(code, u32{0});
  CHECK_EQ(read_text(dir.file("echo.txt")), expected);
}

TEST(contract_network_child_receives_paths_of_the_system_code_page) {
  TempDir dir("code-page");
  std::string self;
  REQUIRE(current_executable_path(self).ok());
  std::string name = "M\xC3\xBCller";
#if defined(_WIN32)
  // The child's argv is in the system code page, whatever the compiler's library
  // uses for paths, so the name is written in that code page here as well.
  if (::GetACP() != CP_UTF8) {
    char text[32] = {0};
    BOOL replaced = FALSE;
    const int length = ::WideCharToMultiByte(CP_ACP, 0, L"M\u00FCller", -1, text, static_cast<int>(sizeof(text)),
                                             nullptr, &replaced);
    if (length == 0 || replaced) return;   // this system cannot write the name at all
    name = text;
  }
#endif
  ProcessSpec spec;
  spec.executable = self;
  spec.arguments = {kChildCase, "echo", dir.file("echo.txt"), name};
  Child child;
  REQUIRE(child.process.spawn(spec).ok());
  u32 code = 1;
  REQUIRE(child.process.wait(code).ok());
  CHECK_EQ(read_text(dir.file("echo.txt")), "<" + name + ">\n");
}

TEST(contract_network_child_does_not_hold_the_port_of_its_parent) {
  TempDir dir("inherit");
  std::string self;
  REQUIRE(current_executable_path(self).ok());
  Socket listener;
  u16 port = 0;
  REQUIRE(tcp_listen("127.0.0.1", 0, listener, port).ok());
  ProcessSpec spec;
  spec.executable = self;
  spec.arguments = {kChildCase, "wait", dir.file("go")};
  spec.inherit_output = true;
  Child child;
  REQUIRE(child.process.spawn(spec).ok());
  listener.reset();
  Socket again;
  u16 bound = 0;
  const Status status = tcp_listen("127.0.0.1", port, again, bound);
  CHECK(child.process.running());
  CHECK_EQ(status.detail, std::string());
  write_text(dir.file("go"), "go");
  u32 code = 1;
  REQUIRE(child.process.wait(code).ok());
  CHECK_EQ(code, u32{0});
}

TEST(contract_network_stream_that_ends_after_the_header_is_truncated) {
  Socket listener;
  u16 port = 0;
  REQUIRE(tcp_listen("127.0.0.1", 0, listener, port).ok());
  RawPeer peer;
  REQUIRE(peer.connect(port));
  Socket accepted;
  std::string name;
  REQUIRE(tcp_accept(listener, accepted, name).ok());
  FramedConnection server(std::move(accepted));
  REQUIRE(send_bytes(peer.connection, frame_header(3, 100)));
  peer.connection.close();
  u32 type = 0;
  std::vector<u8> payload;
  CHECK_EQ(server.recv_frame(type, payload).reason, ReasonCode::FrameTruncated);
}

TEST(contract_network_oversized_declaration_is_rejected_with_a_reason) {
  TempDir dir("oversized");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  RawPeer first;
  REQUIRE(first.connect(coordinator.port()));
  REQUIRE(send_bytes(first.connection,
                     frame_header(static_cast<u32>(MessageType::Hello), kMaxFramePayloadBytes + 1)));
  CHECK(first.receive());
  CHECK_EQ(first.rejected(), ReasonCode::FrameTooLarge);
  RawPeer later;
  REQUIRE(later.greet(coordinator.port(), 1));
  REQUIRE(send_bytes(later.connection, frame_header(static_cast<u32>(MessageType::Publish), 0xFFFFFFFFu)));
  CHECK(later.receive());
  CHECK_EQ(later.rejected(), ReasonCode::FrameTooLarge);
  WorkerClient client;
  CHECK(client.connect(as_publisher(coordinator.port(), 2)).ok());
  client.close();
}

TEST(contract_network_shutdown_ends_idle_connections) {
  TempDir dir("idle");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  RawPeer silent;   // never says HELLO
  REQUIRE(silent.connect(coordinator.port()));
  WorkerClient idle;
  REQUIRE(idle.connect(as_publisher(coordinator.port(), 1)).ok());
  WorkerClient other;
  REQUIRE(other.connect(as_publisher(coordinator.port(), 2)).ok());
  REQUIRE(other.shutdown().ok());
  REQUIRE(coordinator.wait_until_stopped().ok());
  CHECK(coordinator.stop().ok());
}

TEST(contract_network_shutdown_ends_a_peer_that_never_reads) {
  TempDir dir("never-reads");
  const SynthesizedPopulation population = small_population(32);
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient publisher;
  REQUIRE(publisher.connect(as_publisher(coordinator.port(), 1)).ok());
  REQUIRE(publish_all(publisher, population));
  publisher.close();
  RawPeer deaf;
  REQUIRE(deaf.greet(coordinator.port(), 2));
  const int small = 4096;
#if defined(_WIN32)
  (void)::setsockopt(static_cast<SOCKET>(deaf.connection.native()), SOL_SOCKET, SO_RCVBUF,
                     reinterpret_cast<const char*>(&small), sizeof(small));
#else
  (void)::setsockopt(static_cast<int>(deaf.connection.native()), SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
#endif
  ByteWriter request;
  request.u64(1);
  request.u64(0);
  constexpr u64 kRequests = 2500;
  for (u64 i = 0; i < kRequests; ++i) REQUIRE(deaf.send(MessageType::Evaluate, request.data()));
  // The coordinator answers until nobody takes its answers any more.
  u64 handled = 0;
  for (int quiet = 0; quiet < 15;) {
    std::this_thread::sleep_for(milliseconds(20));
    const u64 now = coordinator.frames_handled();
    quiet = now == handled ? quiet + 1 : 0;
    handled = now;
  }
  CHECK(coordinator.stop().ok());
}

TEST(contract_network_taken_port_leaves_the_durable_state_alone) {
  TempDir dir("taken-port");
  const SynthesizedPopulation population = small_population();
  {
    Governor governor;
    REQUIRE(governor.open(serving(dir).governor, population.policy).ok());
    CHECK_EQ(governor.incarnation().value(), u64{1});
    REQUIRE(governor.close().ok());
  }
  Socket taken;
  CoordinatorOptions options = serving(dir);
  REQUIRE(tcp_listen("127.0.0.1", 0, taken, options.port).ok());
  {
    Coordinator coordinator;
    CHECK(!coordinator.start(options, population.policy).ok());
  }
  Governor governor;
  REQUIRE(governor.open(serving(dir).governor, population.policy).ok());
  CHECK_EQ(governor.incarnation().value(), u64{2});
}

TEST(contract_network_coordinator_serves_after_an_earlier_stop) {
  TempDir dir("again");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.stop().ok());
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  CHECK_EQ(coordinator.start(serving(dir), population.policy).code, StatusCode::AlreadyExists);
  {
    WorkerClient client;
    REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  }
  REQUIRE(coordinator.stop().ok());
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient client;
  CHECK(client.connect(as_publisher(coordinator.port(), 1)).ok());
  client.close();
  CHECK(coordinator.stop().ok());
}

TEST(contract_network_failed_final_save_is_reported) {
  TempDir dir("final-save");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  // A directory in the place of the state file: no save can replace it.
  std::error_code ec;
  REQUIRE(std::filesystem::remove(dir.file("state.bin"), ec));
  REQUIRE(std::filesystem::create_directories(std::filesystem::path(dir.file("state.bin")) / "occupied", ec));
  CHECK(!coordinator.stop().ok());
}

TEST(contract_network_refused_connection_hears_the_reason) {
  TempDir dir("refused");
  Coordinator coordinator;
  CoordinatorOptions options = serving(dir);
  options.max_connections = 1;
  REQUIRE(coordinator.start(options, small_population().policy).ok());
  WorkerClient holder;
  REQUIRE(holder.connect(as_publisher(coordinator.port(), 1)).ok());
  HelloRequest hello;
  hello.publisher = PublisherId(2);
  hello.incarnation = IncarnationId(1);
  hello.domain = OversubscriptionDomainId(1);
  std::vector<u8> greeting;
  encode_hello(hello, greeting);
  int informed = 0;
  constexpr int kPeers = 10;
  for (int i = 0; i < kPeers; ++i) {
    RawPeer late;
    REQUIRE(late.connect(coordinator.port()));
    std::this_thread::sleep_for(milliseconds(40));   // the refusal is out before the greeting
    (void)late.send(MessageType::Hello, greeting);
    std::this_thread::sleep_for(milliseconds(20));
    if (late.receive() && late.rejected() == ReasonCode::QueueLimitExceeded) ++informed;
  }
  CHECK_EQ(informed, kPeers);
  holder.close();
}

TEST(contract_network_fence_request_is_acknowledged) {
  TempDir dir("fence");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient fenced;
  REQUIRE(fenced.connect(as_publisher(coordinator.port(), 1)).ok());
  WorkerClient operation;
  REQUIRE(operation.connect(as_publisher(coordinator.port(), 2)).ok());
  Status remote;
  CHECK(operation.fence_publisher(PublisherId(1), ReasonCode::WorkerIncarnationFenced, remote).ok());
  CHECK_EQ(remote.code, StatusCode::Ok);
  CapacitySnapshot capacity = population.capacity;
  PublishAck ack;
  REQUIRE(fenced.publish_capacity(capacity, ack).ok());
  CHECK_EQ(ack.code, StatusCode::Fenced);
  WorkerClient second;
  REQUIRE(second.connect(as_publisher(coordinator.port(), 3)).ok());
  CHECK(second.fence_publisher(PublisherId(99), ReasonCode::WorkerIncarnationFenced, remote).ok());
  CHECK_EQ(remote.code, StatusCode::NotFound);
  // A reason without a meaning never reaches the durable state.
  CHECK(second.fence_publisher(PublisherId(2), static_cast<ReasonCode>(9999), remote).ok());
  CHECK_EQ(remote.reason, ReasonCode::FrameMalformed);
  fenced.close();
  operation.close();
}

TEST(contract_network_evidence_in_a_foreign_name_is_refused) {
  TempDir dir("foreign");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient owner;
  REQUIRE(owner.connect(as_publisher(coordinator.port(), 1, 7)).ok());
  const auto publish_as = [&](RawPeer& peer, u64 publisher, u64 incarnation) {
    CapacitySnapshot snapshot = population.capacity;
    snapshot.generation = CapacitySnapshotGeneration(0);
    snapshot.epoch = FabricEpoch(1);
    snapshot.provenance.publisher = PublisherId(publisher);
    snapshot.provenance.incarnation = IncarnationId(incarnation);
    snapshot.provenance.epoch = FabricEpoch(1);
    snapshot.provenance.sequence = 50;
    snapshot.provenance.evidence_id = EvidenceId(5000 + publisher);
    snapshot.provenance.payload_digest = capacity_snapshot_digest(snapshot);
    std::vector<u8> body;
    encode_capacity_snapshot(snapshot, body);
    ByteWriter w;
    w.u32(static_cast<u32>(EvidenceKind::Capacity));
    w.raw(body.data(), body.size());
    PublishAck ack;
    ack.code = StatusCode::Ok;
    if (!peer.send(MessageType::Publish, w.data()) || !peer.receive() || !decode_publish_ack(peer.answer, ack)) {
      ::otest::fail("the publication was not answered");
    }
    return ack.code;
  };
  RawPeer other;
  REQUIRE(other.greet(coordinator.port(), 2));
  CHECK_EQ(publish_as(other, 1, 7), StatusCode::Denied);
  // The connection of an incarnation that was replaced cannot use the new one.
  RawPeer replaced;
  REQUIRE(replaced.greet(coordinator.port(), 3, 1));
  WorkerClient successor;
  WorkerOptions adopting = as_publisher(coordinator.port(), 3, 2);
  adopting.adopt_incarnation = true;
  REQUIRE(successor.connect(adopting).ok());
  CHECK_EQ(publish_as(replaced, 3, 2), StatusCode::Fenced);
  u64 capacity = 1;
  u64 reservation = 0;
  u64 admission = 0;
  REQUIRE(coordinator.governor()
              .evidence_generations(OversubscriptionDomainId(1), capacity, reservation, admission)
              .ok());
  CHECK_EQ(capacity, u64{0});
  CHECK_EQ(publish_as(other, 2, 1), StatusCode::Ok);
  owner.close();
  successor.close();
  other.connection.close();
  replaced.connection.close();
}

TEST(contract_network_evidence_outside_the_declared_domain_is_refused) {
  TempDir dir("foreign-domain");
  SynthConfig config;
  config.domains = 2;
  config.resources_per_domain = 1;
  const SynthesizedPopulation population = synthesize(config);
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient client;
  REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  CapacitySnapshot foreign = slice_domain(population, OversubscriptionDomainId(2)).capacity;
  foreign.generation = CapacitySnapshotGeneration(0);
  PublishAck ack;
  REQUIRE(client.publish_capacity(foreign, ack).ok());
  CHECK_EQ(ack.code, StatusCode::Denied);
  CapacitySnapshot own = slice_domain(population, OversubscriptionDomainId(1)).capacity;
  own.generation = CapacitySnapshotGeneration(0);
  REQUIRE(client.publish_capacity(own, ack).ok());
  CHECK_EQ(ack.code, StatusCode::Ok);
  client.close();
}

TEST(contract_network_undefined_values_are_malformed) {
  TempDir dir("undefined");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient client;
  REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  CapacitySnapshot capacity = population.capacity;
  capacity.resources[0].health = static_cast<ResourceHealth>(77);
  PublishAck ack;
  REQUIRE(client.publish_capacity(capacity, ack).ok());
  CHECK_EQ(ack.reason, ReasonCode::FrameMalformed);
  client.close();

  std::vector<u8> bytes;
  AdmissionSnapshot admissions = population.admissions;
  REQUIRE(!admissions.records.empty());
  encode_admission_snapshot(admissions, bytes);
  CHECK(decode_admission_snapshot(bytes, admissions));
  admissions.records[0].kind = static_cast<DemandKind>(9);
  encode_admission_snapshot(admissions, bytes);
  CHECK(!decode_admission_snapshot(bytes, admissions));
  Decision decision = honest_decision();
  encode_decision(decision, bytes);
  CHECK(decode_decision(bytes, decision));
  decision.effective_outcome = static_cast<Outcome>(99);
  encode_decision(decision, bytes);
  CHECK(!decode_decision(bytes, decision));
}

TEST(contract_network_shutdown_with_a_payload_is_malformed) {
  TempDir dir("shutdown-payload");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  RawPeer peer;
  REQUIRE(peer.greet(coordinator.port(), 1));
  REQUIRE(peer.send(MessageType::Shutdown, {1, 2, 3}));
  REQUIRE(peer.receive());
  CHECK_EQ(peer.rejected(), ReasonCode::FrameMalformed);
  peer.connection.close();
  if (peer.is(MessageType::ShutdownAck)) return;   // it is not serving any more
  WorkerClient client;
  CHECK(client.connect(as_publisher(coordinator.port(), 1)).ok());
  client.close();
}

TEST(contract_network_tick_out_of_bound_does_not_wedge_the_clock) {
  TempDir dir("tick");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  RawPeer hostile;
  REQUIRE(hostile.greet(coordinator.port(), 9, 1, UINT64_MAX));
  CHECK_EQ(hostile.rejected(), ReasonCode::InvalidField);
  RawPeer second;
  REQUIRE(second.greet(coordinator.port(), 8));
  ByteWriter request;
  request.u64(1);
  request.u64(UINT64_MAX);
  REQUIRE(second.send(MessageType::Evaluate, request.data()));
  REQUIRE(second.receive());
  CHECK_EQ(second.rejected(), ReasonCode::InvalidField);
  hostile.connection.close();
  second.connection.close();
  WorkerClient client;
  REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  REQUIRE(publish_all(client, population));
  Decision decision;
  REQUIRE(client.evaluate(OversubscriptionDomainId(1), 0, decision).ok());
  CHECK_EQ(decision.evaluation.outcome, Outcome::WithinPolicy);
  client.close();
}

TEST(contract_network_large_decision_arrives_complete) {
  TempDir dir("complete");
  constexpr u32 kResources = 100;
  const SynthesizedPopulation population = small_population(kResources, kResources);
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  WorkerClient client;
  REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  REQUIRE(publish_all(client, population));
  Decision decision;
  REQUIRE(client.evaluate(OversubscriptionDomainId(1), 0, decision).ok());
  CHECK_EQ(decision.evaluation.resources.size(), std::size_t{kResources});
  CHECK(evaluation_result_digest(decision.evaluation) == decision.evaluation.result_digest);
  client.close();
}

TEST(contract_network_decision_for_an_uncovered_domain_arrives) {
  TempDir dir("uncovered");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  WorkerClient client;
  REQUIRE(client.connect(as_publisher(coordinator.port(), 1)).ok());
  Decision decision;
  CHECK_EQ(client.evaluate(OversubscriptionDomainId(5), 0, decision).detail, std::string());
  CHECK_EQ(decision.evaluation.outcome, Outcome::Unknown);
  CHECK_EQ(decision.evaluation.reason, ReasonCode::DomainNotInPolicy);
  client.close();
}

TEST(contract_network_client_refuses_a_decision_that_misses_its_digest) {
  const auto ask = [](const Decision& decision, Decision& received) {
    ScriptedCoordinator coordinator(decision);
    WorkerClient client;
    if (!coordinator.ready() || !client.connect(as_publisher(coordinator.port(), 1)).ok()) {
      return Status::failure(StatusCode::InternalError, ReasonCode::Internal, "no connection");
    }
    const Status status = client.evaluate(OversubscriptionDomainId(1), 0, received);
    client.close();
    return status;
  };
  Decision received;
  CHECK(ask(honest_decision(), received).ok());
  CHECK_EQ(received.authorized_increment_units, u64{40});
  Decision more = honest_decision();
  more.authorized_increment_units = 4000;
  received = Decision{};
  CHECK_EQ(ask(more, received).code, StatusCode::IntegrityFailure);
  CHECK_EQ(received.authorized_increment_units, u64{0});
  Decision wider = honest_decision();
  wider.evaluation.accounting.ceiling_total = 4000;
  CHECK_EQ(ask(wider, received).code, StatusCode::IntegrityFailure);
}

TEST(contract_network_every_field_of_a_decision_is_transported) {
  // Each number is different, so a field that is lost, shortened, or exchanged
  // with another one changes the second encoding or the digests.
  u64 next = 0x0102030405060708ULL;
  const auto number = [&next] { return next += 0x0101010101010101ULL; };
  const auto small = [&next] { return static_cast<u32>(next += 0x0101010101010101ULL); };
  Decision sent = honest_decision();
  sent.evaluation.detail = "detail";
  sent.evaluation.reason = ReasonCode::Internal;
  DomainAccounting& a = sent.evaluation.accounting;
  a.pool = PoolId(number());
  for (u64* field : {&a.physical_capacity, &a.usable_capacity, &a.effective_usable_capacity, &a.guarantees_total,
                     &a.emergency_reserve, &a.min_protected_headroom, &a.protected_required, &a.floor_required,
                     &a.configured_ratio.num, &a.configured_ratio.den, &a.effective_ratio.num,
                     &a.effective_ratio.den, &a.configured_ratio_ppm, &a.effective_ratio_ppm, &a.ceiling_total,
                     &a.contingent_ceiling, &a.contingent_committed, &a.contingent_pending, &a.burst_committed,
                     &a.guaranteed_admitted, &a.contingent_free, &a.committed_total, &a.overage,
                     &a.protected_headroom, &a.used_ppm_of_ceiling, &a.exposure, &a.risk_budget_ceiling,
                     &a.risk_exposure_remaining, &a.out_of_scope_guarantees, &a.out_of_scope_demand}) {
    *field = number();
  }
  a.degraded_resources = small();
  a.failed_resources = small();
  a.ratio_reduced_by_degradation = true;
  a.risk_budget_exceeded = true;
  a.approaching_limit = true;
  a.binding_constraint = Constraint::BurstPoolCap;
  constexpr u32 kResources = 4096;
  constexpr u32 kIntents = 64;
  for (u32 i = 0; i < kResources; ++i) {
    ResourceAccounting r;
    r.resource = ResourceId(number());
    r.pool = PoolId(number());
    r.health = static_cast<ResourceHealth>(i % 4);
    for (u64* field : {&r.physical_capacity, &r.usable_capacity, &r.effective_usable_capacity, &r.guarantees,
                       &r.contingent_committed, &r.contingent_pending, &r.ceiling, &r.contingent_ceiling,
                       &r.contingent_free, &r.overage, &r.protected_headroom}) {
      *field = number();
    }
    r.binding_constraint = static_cast<Constraint>(i % 14);
    sent.evaluation.resources.push_back(r);
  }
  for (u32 i = 0; i < kIntents; ++i) {
    CorrectiveIntent intent;
    intent.kind = static_cast<CorrectiveKind>(i % 8);
    intent.target = static_cast<CorrectiveTarget>(i % 4);
    intent.domain = OversubscriptionDomainId(number());
    intent.resource = ResourceId(number());
    intent.pool = PoolId(number());
    intent.service_class = ServiceClassId(number());
    intent.amount_units = number();
    intent.reason = static_cast<ReasonCode>(i);
    intent.rationale = std::string(256, 'r');
    sent.evaluation.intents.push_back(intent);
  }
  AuthorityVector& v = sent.evaluation.authority;
  v.domain = OversubscriptionDomainId(number());
  v.domain_generation = DomainGeneration(number());
  v.policy = OversubscriptionPolicyId(number());
  v.policy_generation = PolicyGeneration(number());
  v.capacity_generation = CapacitySnapshotGeneration(number());
  v.reservation_generation = ReservationSnapshotGeneration(number());
  v.admission_generation = AdmissionSnapshotGeneration(number());
  v.risk_budget = RiskBudgetId(number());
  v.risk_budget_generation = RiskBudgetGeneration(number());
  v.epoch = FabricEpoch(number());
  v.resource_set_fold = number();
  v.input_digest = sha256("evidence");
  sent.evaluation.fence_required = true;
  finalize_evaluation_result(sent.evaluation);
  sent.confirmations = small();
  sent.issued_tick = number();
  sent.decision_digest = decision_digest_of(sent);
  std::vector<u8> bytes;
  encode_decision(sent, bytes);
  CHECK(bytes.size() <= kMaxFramePayloadBytes);
  Decision received;
  REQUIRE(decode_decision(bytes, received));
  CHECK_EQ(received.evaluation.resources.size(), std::size_t{kResources});
  CHECK_EQ(received.evaluation.intents.size(), std::size_t{kIntents});
  CHECK(evaluation_result_digest(received.evaluation) == sent.evaluation.result_digest);
  CHECK(decision_digest_of(received) == sent.decision_digest);
  CHECK_EQ(received.confirmations, sent.confirmations);
  std::vector<u8> again;
  encode_decision(received, again);
  CHECK(again == bytes);
}

TEST(contract_network_rejected_client_is_not_connected) {
  TempDir dir("rejected");
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), small_population().policy).ok());
  WorkerClient first;
  REQUIRE(first.connect(as_publisher(coordinator.port(), 1, 1)).ok());
  CHECK(first.connected());
  WorkerClient second;
  CHECK_EQ(second.connect(as_publisher(coordinator.port(), 1, 2)).reason, ReasonCode::PublisherIncarnationStale);
  CHECK(!second.connected());
  first.close();
  CHECK(!first.connected());
}

TEST(contract_network_evidence_ids_of_two_publishers_do_not_collide) {
  TempDir dir("ids");
  const SynthesizedPopulation population = small_population();
  Coordinator coordinator;
  REQUIRE(coordinator.start(serving(dir), population.policy).ok());
  const auto publish = [&](u64 publisher, u64 incarnation, bool adopt, u64 usable) {
    WorkerClient client;
    WorkerOptions options = as_publisher(coordinator.port(), publisher, incarnation);
    options.adopt_incarnation = adopt;
    PublishAck ack;
    ack.code = StatusCode::InternalError;
    if (!client.connect(options).ok()) return ack.code;
    CapacitySnapshot capacity = population.capacity;
    capacity.generation = CapacitySnapshotGeneration(0);
    capacity.resources[0].usable_capacity = usable;
    (void)client.publish_capacity(capacity, ack);
    client.close();
    return ack.code;
  };
  CHECK_EQ(publish(1, 1, false, 9000), StatusCode::Ok);
  CHECK_EQ(publish(2, 1, false, 8000), StatusCode::Ok);
  // Incarnations taken from a clock in microseconds are as good as small ones.
  constexpr u64 kClock = 1700000000000000ULL;
  CHECK_EQ(publish(3, 100 * kClock, false, 7000), StatusCode::Ok);
  CHECK_EQ(publish(3, 100 * kClock + 1, true, 6000), StatusCode::Ok);
}

TEST(contract_network_program_refuses_a_repeated_option) {
  TempDir dir("repeated");
  Socket unused;
  u16 port = 0;
  REQUIRE(tcp_listen("127.0.0.1", 0, unused, port).ok());
  unused.reset();
  ProcessSpec spec;
  spec.executable = OVERSUB_DIST_BINARY;
  const auto exit_code_of = [&](std::vector<std::string> arguments) {
    spec.arguments = std::move(arguments);
    Child child;
    u32 code = 99;
    if (!child.process.spawn(spec).ok() || !child.process.wait(code).ok()) return u32{98};
    return code;
  };
  const std::string number = std::to_string(port);
  CHECK_EQ(exit_code_of({"worker", "--port", number}), u32{3});   // nobody listens there
  CHECK_EQ(exit_code_of({"worker", "--port", number, "--domain", "1", "--domain", "2"}), u32{2});
  CHECK_EQ(exit_code_of({"worker", "--port", "70000"}), u32{2});
  CHECK_EQ(exit_code_of({"worker", "--port", "1x"}), u32{2});
  CHECK_EQ(exit_code_of({"worker", "--port"}), u32{2});
  CHECK_EQ(exit_code_of({"worker", "--port", number, "extra"}), u32{2});
}

TEST(contract_network_worker_fails_when_its_replay_is_refused) {
  TempDir dir("replay");
  ScriptedCoordinator coordinator(honest_decision());
  REQUIRE(coordinator.ready());
  ProcessSpec spec;
  spec.executable = OVERSUB_DIST_BINARY;
  spec.arguments = {"worker", "--port", std::to_string(coordinator.port()), "--resources", "1", "--replay",
                    "--report", dir.file("report.txt")};
  Child child;
  REQUIRE(child.process.spawn(spec).ok());
  u32 code = 99;
  REQUIRE(child.process.wait(code).ok());
  CHECK_EQ(code, u32{7});
  CHECK(read_text(dir.file("report.txt")).find("replay_code=Stale") != std::string::npos);
}

#endif  // OVERSUB_DIST_BINARY
