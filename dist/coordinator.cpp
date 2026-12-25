#include "coordinator.hpp"

#include <chrono>
#include <deque>
#include <exception>
#include <utility>

namespace oversub {
namespace dist {
namespace {

// A peer that never reads its answers fails the send after this time, so it
// cannot hold its connection slot or a shutdown for ever.
constexpr u32 kSendTimeoutMs = 5000;
// Refused connections that stay open until their peer has read the reason.
constexpr std::size_t kMaxRefusedConnections = 64;

Status reject_with(FramedConnection& connection, const Status& status) {
  std::vector<u8> payload;
  encode_status(status, payload);
  return connection.send_frame(static_cast<u32>(MessageType::Reject), payload);
}

}  // namespace

Coordinator::Coordinator() = default;

Coordinator::~Coordinator() { (void)stop(); }

Status Coordinator::start(const CoordinatorOptions& options, OversubscriptionPolicy policy) {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  if (accept_thread_.joinable()) {
    return Status::failure(StatusCode::AlreadyExists, ReasonCode::None, "coordinator is already started");
  }
  options_ = options;
  if (options_.max_connections == 0) {
    return Status::failure(StatusCode::InvalidArgument, ReasonCode::LimitExceeded,
                           "max_connections must be non-zero");
  }
  if (options_.max_frames_per_connection == 0) {
    return Status::failure(StatusCode::InvalidArgument, ReasonCode::LimitExceeded,
                           "max_frames_per_connection must be non-zero");
  }
  // The port comes first: opening the durable state starts a new incarnation, and
  // a coordinator that cannot serve must not do that.
  Status status = tcp_listen(options_.address, options_.port, listener_, port_);
  if (!status.ok()) return status;
  status = governor_.open(options_.governor, std::move(policy));
  if (!status.ok()) {
    listener_.reset();
    return status;
  }
  stop_requested_.store(false);   // a stop() before this start() is over
  {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = true;
  }
  accept_thread_ = std::thread([this] { accept_loop(); });
  return Status::success();
}

Status Coordinator::wait_until_stopped() {
  std::unique_lock<std::mutex> lock(mutex_);
  cv_.wait(lock, [this] { return !running_; });
  return Status::success();
}

Status Coordinator::serve(const CoordinatorOptions& options, OversubscriptionPolicy policy) {
  Status status = start(options, std::move(policy));
  if (!status.ok()) return status;
  status = wait_until_stopped();
  Status stop_status = stop();
  if (!status.ok()) return status;
  return stop_status;
}

Status Coordinator::stop() {
  std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
  request_stop();
  if (accept_thread_.joinable()) accept_thread_.join();
  for (auto& handler : handlers_) {
    std::lock_guard<std::mutex> lock(handler.session->mutex);
    handler.session->stopping = true;
    if (handler.session->receiving) handler.session->connection.interrupt();
  }
  for (auto& handler : handlers_) {
    if (handler.thread.joinable()) handler.thread.join();
  }
  handlers_.clear();
  listener_.reset();
  return governor_.close();
}

void Coordinator::request_stop() {
  const bool was_stopped = stop_requested_.exchange(true);
  if (!was_stopped) (void)wake_listener();
}

// A self-connection makes the blocking accept() return deterministically without
// relying on close-while-accepting semantics.
Status Coordinator::wake_listener() {
  if (!listener_.valid()) return Status::success();
  Socket socket;
  // A listener on every interface is reached through the loopback one.
  const bool any = options_.address == "0.0.0.0";
  Status status = tcp_connect(any ? std::string("127.0.0.1") : options_.address, port_, socket);
  if (!status.ok()) {
    listener_.interrupt();   // no connection to spare: end the waiting accept itself
    return status;
  }
  socket.reset();
  return Status::success();
}

void Coordinator::reap_handlers() {
  for (auto it = handlers_.begin(); it != handlers_.end();) {
    if (it->session->finished.load()) {
      if (it->thread.joinable()) it->thread.join();
      it = handlers_.erase(it);
    } else {
      ++it;
    }
  }
}

void Coordinator::accept_loop() {
  std::deque<FramedConnection> refused;
  while (!stop_requested_.load()) {
    Socket client;
    std::string peer;
    Status status = tcp_accept(listener_, client, peer);
    if (!status.ok()) {
      // One connection that could not be accepted (a peer that is gone again, no
      // free descriptor) never ends the service.
      if (stop_requested_.load()) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      continue;
    }
    if (stop_requested_.load()) break;   // the wake connection
    reap_handlers();
    if (handlers_.size() >= options_.max_connections) {
      FramedConnection rejected(std::move(client));
      rejected.set_peer(peer);
      rejected.set_send_timeout(kSendTimeoutMs);
      (void)reject_with(rejected, Status::failure(StatusCode::Busy, ReasonCode::QueueLimitExceeded,
                                                  "connection limit reached"));
      // Closing now would reset the connection as soon as the peer's HELLO
      // arrives, and the peer would lose the reason.
      rejected.finish_sending();
      refused.push_back(std::move(rejected));
      if (refused.size() > kMaxRefusedConnections) refused.pop_front();
      continue;
    }
    auto session = std::make_shared<Session>();
    session->connection = FramedConnection(std::move(client));
    session->connection.set_peer(peer);
    session->connection.set_send_timeout(kSendTimeoutMs);
    connections_.fetch_add(1);
    try {
      handlers_.push_back(Handler{std::thread(), session});
      handlers_.back().thread = std::thread([this, session] {
        // A connection handler must never let an exception escape the thread:
        // it would terminate the whole coordinator process.
        try {
          handle_connection(*session);
        } catch (...) {
        }
        session->connection.close();
        session->finished.store(true);
      });
    } catch (const std::exception&) {
      // No thread for it: the connection is dropped and the service goes on.
      session->connection.close();
      session->finished.store(true);
    }
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
  }
  cv_.notify_all();
}

Status Coordinator::receive(Session& session, u32& type, std::vector<u8>& payload) {
  {
    std::lock_guard<std::mutex> lock(session.mutex);
    if (session.stopping) {
      return Status::failure(StatusCode::ShuttingDown, ReasonCode::ShuttingDown, "coordinator is stopping");
    }
    session.receiving = true;
  }
  Status status = session.connection.recv_frame(type, payload);
  {
    std::lock_guard<std::mutex> lock(session.mutex);
    session.receiving = false;
  }
  // A declared length above the bound is a protocol violation like any other: the
  // peer hears the reason.
  if (status.reason == ReasonCode::FrameTooLarge) (void)reject_with(session.connection, status);
  return status;
}

void Coordinator::handle_connection(Session& session) {
  FramedConnection& connection = session.connection;
  u32 type = 0;
  std::vector<u8> payload;
  Status status = receive(session, type, payload);
  if (!status.ok()) return;
  if (type != static_cast<u32>(MessageType::Hello)) {
    (void)reject_with(connection,
                      Status::failure(StatusCode::InvalidArgument, ReasonCode::ProtocolViolation,
                                      "the first frame must be HELLO"));
    return;
  }
  HelloRequest hello;
  if (!decode_hello(payload, hello)) {
    (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                  "HELLO payload is malformed"));
    return;
  }
  if (hello.protocol_version != kProtocolVersion) {
    (void)reject_with(connection, Status::failure(StatusCode::Unsupported, ReasonCode::PublisherProtocolMismatch,
                                                  "protocol version mismatch"));
    return;
  }
  // The runtime clock never moves back. A tick no evidence may carry would make
  // every later publication stale for ever.
  if (hello.tick > kHardMaxTicks) {
    (void)reject_with(connection, Status::failure(StatusCode::OutOfRange, ReasonCode::InvalidField,
                                                  "HELLO tick is out of bound"));
    return;
  }
  Status registration = hello.adopt_incarnation
                            ? governor_.adopt_incarnation(hello.publisher, hello.incarnation,
                                                          governor_.epoch(), hello.tick)
                            : governor_.register_publisher(hello.publisher, hello.incarnation,
                                                           governor_.epoch(), hello.tick);
  if (!registration.ok() &&
      hello.adopt_incarnation &&
      registration.reason == ReasonCode::PublisherNotRegistered) {
    registration = governor_.register_publisher(hello.publisher, hello.incarnation, governor_.epoch(), hello.tick);
  }
  if (!registration.ok()) {
    (void)reject_with(connection, registration);
    return;
  }
  HelloResponse response;
  response.protocol_version = kProtocolVersion;
  response.epoch = governor_.epoch();
  response.policy_generation = governor_.policy_generation();
  status = governor_.evidence_generations(hello.domain, response.capacity_generation,
                                          response.reservation_generation, response.admission_generation);
  (void)status;
  if (hello.publisher.valid()) (void)governor_.publisher_sequence(hello.publisher, response.last_sequence);
  {
    std::vector<u8> encoded;
    encode_hello_response(response, encoded);
    status = connection.send_frame(static_cast<u32>(MessageType::HelloAck), encoded);
    if (!status.ok()) return;
  }

  // Evidence belongs to the publisher, the incarnation, and the domain this
  // connection declared in its HELLO; it cannot speak for another publisher.
  const auto speaks_for = [&hello](OversubscriptionDomainId domain, const Provenance& provenance) {
    if (!(provenance.publisher == hello.publisher)) {
      return Status::failure(StatusCode::Denied, ReasonCode::PublisherNotRegistered,
                             "evidence names a publisher this connection did not register");
    }
    if (!(provenance.incarnation == hello.incarnation)) {
      return Status::failure(StatusCode::Fenced, ReasonCode::PublisherIncarnationStale,
                             "evidence names an incarnation this connection did not register");
    }
    if (!(domain == hello.domain)) {
      return Status::failure(StatusCode::Denied, ReasonCode::EvidenceContradictory,
                             "evidence names a domain this connection did not declare");
    }
    return Status::success();
  };

  u64 frames = 0;
  while (!stop_requested_.load()) {
    status = receive(session, type, payload);
    if (!status.ok()) return;
    frames_.fetch_add(1);
    if (++frames > options_.max_frames_per_connection) {
      (void)reject_with(connection, Status::failure(StatusCode::OutOfRange, ReasonCode::QueueLimitExceeded,
                                                    "frame budget for this connection is exhausted"));
      return;
    }
    switch (static_cast<MessageType>(type)) {
      case MessageType::Publish: {
        ByteReader reader(payload);
        u32 kind = 0;
        if (!reader.u32(kind)) {
          (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                        "PUBLISH header is malformed"));
          return;
        }
        std::vector<u8> body(payload.begin() + static_cast<std::ptrdiff_t>(reader.offset()), payload.end());
        PublishAck ack;
        if (kind == static_cast<u32>(EvidenceKind::Capacity)) {
          CapacitySnapshot snapshot;
          if (!decode_capacity_snapshot(body, snapshot)) {
            (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                          "capacity snapshot is malformed"));
            return;
          }
          IngestOutcome outcome;
          outcome.status = speaks_for(snapshot.domain, snapshot.provenance);
          if (outcome.status.ok()) outcome = governor_.ingest_capacity(snapshot);
          ack.code = outcome.status.code;
          ack.reason = outcome.status.reason;
          ack.detail = outcome.status.detail;
          ack.generation = outcome.generation;
          ack.duplicate = outcome.duplicate;
        } else if (kind == static_cast<u32>(EvidenceKind::Reservation)) {
          ReservationSnapshot snapshot;
          if (!decode_reservation_snapshot(body, snapshot)) {
            (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                          "reservation snapshot is malformed"));
            return;
          }
          IngestOutcome outcome;
          outcome.status = speaks_for(snapshot.domain, snapshot.provenance);
          if (outcome.status.ok()) outcome = governor_.ingest_reservations(snapshot);
          ack.code = outcome.status.code;
          ack.reason = outcome.status.reason;
          ack.detail = outcome.status.detail;
          ack.generation = outcome.generation;
          ack.duplicate = outcome.duplicate;
        } else if (kind == static_cast<u32>(EvidenceKind::Admission)) {
          AdmissionSnapshot snapshot;
          if (!decode_admission_snapshot(body, snapshot)) {
            (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                          "admission snapshot is malformed"));
            return;
          }
          IngestOutcome outcome;
          outcome.status = speaks_for(snapshot.domain, snapshot.provenance);
          if (outcome.status.ok()) outcome = governor_.ingest_admissions(snapshot);
          ack.code = outcome.status.code;
          ack.reason = outcome.status.reason;
          ack.detail = outcome.status.detail;
          ack.generation = outcome.generation;
          ack.duplicate = outcome.duplicate;
        } else {
          (void)reject_with(connection, Status::failure(StatusCode::InvalidArgument, ReasonCode::EvidenceMalformed,
                                                        "unknown evidence kind"));
          return;
        }
        std::vector<u8> encoded;
        encode_publish_ack(ack, encoded);
        if (!connection.send_frame(static_cast<u32>(MessageType::PublishAck), encoded).ok()) return;
        break;
      }
      case MessageType::Evaluate: {
        ByteReader reader(payload);
        u64 domain = 0;
        u64 tick = 0;
        if (!reader.u64(domain) || !reader.u64(tick) || !reader.at_end()) {
          (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                        "EVALUATE payload is malformed"));
          return;
        }
        if (tick > kHardMaxTicks) {
          (void)reject_with(connection, Status::failure(StatusCode::OutOfRange, ReasonCode::InvalidField,
                                                        "EVALUATE tick is out of bound"));
          return;
        }
        EvaluationRequest request;
        request.domain = OversubscriptionDomainId(domain);
        request.tick = tick;
        Decision decision;
        const Status evaluated = governor_.evaluate(request, decision);
        if (!evaluated.ok()) {
          (void)reject_with(connection, evaluated);
          return;
        }
        std::vector<u8> encoded;
        encode_decision(decision, encoded);
        if (!connection.send_frame(static_cast<u32>(MessageType::DecisionMessage), encoded).ok()) return;
        break;
      }
      case MessageType::Revalidate: {
        Decision decision;
        if (!decode_revalidate_request(payload, decision)) {
          (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                        "REVALIDATE payload is malformed"));
          return;
        }
        RevalidationReport report;
        const Status revalidated = governor_.revalidate(decision, report);
        RevalidateAck ack;
        if (!revalidated.ok()) {
          ack.valid = false;
          ack.reason = revalidated.reason;
          ack.detail = revalidated.detail;
        } else {
          ack.valid = report.valid;
          ack.reason = report.reason;
          ack.detail = report.detail;
        }
        std::vector<u8> encoded;
        encode_revalidate_ack(ack, encoded);
        if (!connection.send_frame(static_cast<u32>(MessageType::RevalidateAck), encoded).ok()) return;
        break;
      }
      case MessageType::FencePublisher: {
        ByteReader reader(payload);
        u64 publisher = 0;
        u32 reason = 0;
        if (!reader.u64(publisher) || !reader.u32(reason) || !reader.at_end() || !known_reason(reason)) {
          (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                        "FENCE_PUBLISHER payload is malformed"));
          return;
        }
        const Status fenced = governor_.fence_publisher(PublisherId(publisher), static_cast<ReasonCode>(reason));
        PublishAck ack;
        ack.code = fenced.code;
        ack.reason = fenced.reason;
        ack.detail = fenced.detail;
        std::vector<u8> encoded;
        encode_publish_ack(ack, encoded);
        if (!connection.send_frame(static_cast<u32>(MessageType::PublishAck), encoded).ok()) return;
        break;
      }
      case MessageType::Shutdown: {
        if (!payload.empty()) {
          (void)reject_with(connection, Status::failure(StatusCode::CorruptData, ReasonCode::FrameMalformed,
                                                        "SHUTDOWN carries no payload"));
          return;
        }
        std::vector<u8> encoded;
        encode_status(Status::success(), encoded);
        (void)connection.send_frame(static_cast<u32>(MessageType::ShutdownAck), encoded);
        connection.close();
        request_stop();
        return;
      }
      default:
        (void)reject_with(connection, Status::failure(StatusCode::InvalidArgument, ReasonCode::ProtocolViolation,
                                                      "unexpected message type"));
        return;
    }
  }
}

}  // namespace dist
}  // namespace oversub
