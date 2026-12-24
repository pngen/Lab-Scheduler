// Documented contracts of the coordinator, its client, and the worker agent,
// over real loopback connections.

#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "lab_scheduler/cluster.hpp"
#include "lab_scheduler/lab_profiles.hpp"
#include "lab_scheduler/persistence.hpp"
#include "lab_scheduler/process.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using namespace lab_scheduler;

namespace {

constexpr std::uint64_t kWorker = 0x91;
constexpr std::uint64_t kBoot = 0x92;

/// A coordinator that serves until the fixture ends.
struct Served {
    CoordinatorServer server{};
    std::thread thread{};
    Status stopped{};
    bool ok = false;

    explicit Served(const CoordinatorConfig& config = CoordinatorConfig{}) {
        const Result<CoordinatorStatus> status = server.start(config);
        ok = status.ok();
        LS_CHECK_MESSAGE(ok, status.status().to_string());
        if (ok) {
            thread = std::thread([this]() { stopped = server.run(); });
        }
    }
    ~Served() { stop(); }

    void stop() {
        server.request_shutdown();
        if (thread.joinable()) {
            thread.join();
        }
    }

    CoordinatorClient connect() const {
        Result<CoordinatorClient> client = CoordinatorClient::connect(server.port());
        LS_CHECK(client.ok());
        return client.ok() ? client.take() : CoordinatorClient{};
    }
};

Status say_hello(CoordinatorClient& client, std::uint64_t worker = kWorker, std::uint64_t boot = kBoot) {
    HelloMessage hello;
    hello.worker = WorkerId::from_value(worker);
    hello.boot = WorkerBootId::from_value(boot);
    HelloAckMessage ack;
    return client.call_hello(hello, ack);
}

/// The outcome of a registration, whether it arrives as an answer or an error.
ErrorCode advertise(CoordinatorClient& client, const ResourceAdvertisement& advertisement) {
    ResourceMessage message;
    message.advertisement = advertisement;
    ResourceAckMessage ack;
    const Status status = client.call_register(message, ack);
    return status.ok() ? ack.code : status.code;
}

DecisionMessage schedule(CoordinatorClient& client, std::uint64_t id, const std::string& workload) {
    ScheduleMessage message;
    message.request = test::request_of(id, id + 0x100, {test::requirement_of(ResourceClass::Gpu, "gpu")});
    message.request.workload = workload;
    DecisionMessage decision;
    const Status status = client.call_schedule(message, decision);
    if (!status.ok()) {
        decision.failure = status.code;
    }
    return decision;
}

struct ScratchDirectory {
    std::filesystem::path path{};

    explicit ScratchDirectory(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("lab-scheduler-server-contract-" + name + "-" +
                                                         std::to_string(current_process_id()))) {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
        std::filesystem::create_directories(path, ignored);
    }
    ~ScratchDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    [[nodiscard]] std::string file(const std::string& name) const { return (path / name).string(); }
};

/// Makes every later save fail: a directory that is not empty cannot be replaced.
void block_saves(const std::string& state_path) {
    std::error_code ignored;
    std::filesystem::remove(state_path, ignored);
    std::filesystem::create_directories(std::filesystem::path(state_path) / "occupied", ignored);
}

}  // namespace

// --- replies and pushed frames --------------------------------------------------

LS_TEST(contract_an_assignment_is_not_taken_for_a_reply) {
    Served served;
    CoordinatorClient worker = served.connect();
    CoordinatorClient controller = served.connect();
    LS_CHECK(say_hello(worker).ok());
    LS_CHECK_EQ(advertise(worker, test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)), ErrorCode::Ok);
    LS_CHECK_EQ(schedule(controller, 0x1, "first").outcome, DecisionOutcome::Placed);
    std::string text;
    // This answer leaves after the assignment, so the assignment is waiting.
    LS_CHECK(controller.call_inspect("epoch", text).ok());
    text.clear();
    LS_CHECK(worker.call_inspect("epoch", text).ok());
    LS_CHECK(text.find("epoch-") != std::string::npos);
    std::vector<std::byte> storage;
    const Result<FrameView> pushed = worker.receive(storage);
    LS_CHECK(pushed.ok() && pushed.value().type == MessageType::Assign);
}

LS_TEST(contract_a_refusal_reaches_the_caller_with_its_code) {
    Served served;
    LS_CHECK(served.server.engine().worker_connected(WorkerId::from_value(kWorker), WorkerBootId::from_value(kBoot))
                 .status.ok());
    LS_CHECK(served.server.engine().worker_connected(WorkerId::from_value(kWorker), WorkerBootId::from_value(0x93))
                 .status.ok());
    CoordinatorClient stale = served.connect();
    LS_CHECK_EQ(say_hello(stale).code, ErrorCode::StaleWorker);
    std::string text;
    LS_CHECK(stale.call_inspect("epoch", text).ok());
}

LS_TEST(contract_a_reply_beyond_the_frame_size_is_reported) {
    CoordinatorConfig config;
    config.limits.max_frame_size = 2048;
    Served served(config);
    for (std::uint64_t index = 0; index < 32; ++index) {
        LS_CHECK(served.server.engine()
                     .register_resource(test::gpu_resource(0x100 + index, kWorker, kBoot, "host-a", 1))
                     .ok());
    }
    CoordinatorClient client = served.connect();
    std::string text;
    LS_CHECK_EQ(client.call_inspect("resources", text).code, ErrorCode::ResourceExhausted);
    LS_CHECK(client.call_inspect("epoch", text).ok());
}

LS_TEST(contract_a_shutdown_with_trailing_bytes_is_refused) {
    Served served;
    CoordinatorClient client = served.connect();
    std::vector<std::byte> storage;
    LS_CHECK(!client.transact(MessageType::Shutdown, {std::byte{1}}, storage).ok());
    std::string text;
    LS_CHECK(client.call_inspect("epoch", text).ok());
}

LS_TEST(contract_a_reassigned_placement_keeps_its_workload) {
    Served served;
    CoordinatorClient worker = served.connect();
    CoordinatorClient controller = served.connect();
    LS_CHECK(say_hello(worker).ok());
    LS_CHECK_EQ(advertise(worker, test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)), ErrorCode::Ok);
    const DecisionMessage decision = schedule(controller, 0x1, "train");
    CancelPlacementMessage move;
    move.placement = decision.placement.id;
    move.generation = decision.placement.generation;
    move.epoch = decision.placement.epoch;
    move.reason = "move";
    LifecycleAckMessage moved;
    LS_CHECK(controller.call_reassign(move, moved).ok() && moved.code == ErrorCode::Ok);
    for (int assignment = 0; assignment < 2; ++assignment) {
        std::vector<std::byte> storage;
        const Result<FrameView> pushed = worker.receive(storage);
        LS_CHECK(pushed.ok() && pushed.value().type == MessageType::Assign);
        if (pushed.ok()) {
            const Result<AssignMessage> assign = decode_assign(pushed.value().payload, Limits{});
            LS_CHECK(assign.ok() && assign.value().workload == "train");
        }
    }
}

// --- worker connections ---------------------------------------------------------

LS_TEST(contract_an_incarnation_has_one_connection) {
    Served served;
    CoordinatorClient worker = served.connect();
    LS_CHECK(say_hello(worker).ok());
    LS_CHECK_EQ(advertise(worker, test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)), ErrorCode::Ok);
    {
        CoordinatorClient replay = served.connect();
        LS_CHECK(!say_hello(replay).ok());
    }
    LS_CHECK(say_hello(worker).ok());  // repeating its own identity is harmless
    const Result<ResourceRecord> resource = served.server.engine().get_resource(ResourceId::from_value(0x100));
    LS_CHECK(resource.ok() && resource.value().dynamic_authoritative);
}

LS_TEST(contract_a_connection_keeps_its_worker_identity) {
    Served served;
    CoordinatorClient worker = served.connect();
    LS_CHECK(say_hello(worker).ok());
    LS_CHECK(!say_hello(worker, 0x95, 0x96).ok());
}

LS_TEST(contract_a_worker_resource_comes_from_its_own_connection) {
    Served served;
    CoordinatorClient other = served.connect();
    LS_CHECK_EQ(advertise(other, test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)), ErrorCode::Unauthorized);
    LS_CHECK(served.server.engine().list_resources().empty());
}

LS_TEST(contract_work_refused_at_the_start_is_not_executed) {
    static_cast<void>(network_runtime());
    // The coordinator of this test cancels the placement between the
    // acknowledgement of the assignment and the report that it runs.
    TcpListener listener;
    LS_CHECK(listener.listen_loopback(0, 1).ok());
    bool executed = false;
    std::thread agent_thread([&]() {
        WorkerConfig config;
        config.worker = WorkerId::from_value(kGammaWorkerId);
        config.boot = WorkerBootId::from_value(kBoot);
        config.profile = "gamma";
        config.port = listener.bound_port();
        WorkerAgent agent;
        const auto task = [&executed](const AuthorityEnvelope&, std::string&) {
            executed = true;
            return Status{};
        };
        if (agent.start(config, task).ok()) {
            static_cast<void>(agent.run());
        }
    });
    std::string peer;
    Result<TcpSocket> connection = listener.accept_one(peer);
    LS_CHECK(connection.ok());
    const Limits limits;
    bool assigned = false;
    std::vector<std::byte> storage;
    while (connection.ok()) {
        const Result<FrameView> frame = receive_frame(connection.value(), limits, storage);
        if (!frame.ok()) {
            break;
        }
        const std::uint64_t correlation = frame.value().correlation_id;
        const auto reply = [&](MessageType type, const Result<std::vector<std::byte>>& payload) {
            LS_CHECK(send_frame(connection.value(), type, correlation, 1, payload.value()).ok());
        };
        const MessageType type = frame.value().type;
        if (type == MessageType::Hello) {
            HelloAckMessage ack;
            ack.epoch = CoordinatorEpoch::from_value(1);
            reply(MessageType::HelloAck, encode_hello_ack(ack, limits));
        } else if (type == MessageType::RegisterResource) {
            const Result<ResourceMessage> message = decode_resource_message(frame.value().payload, limits);
            reply(MessageType::ResourceAck, encode_resource_ack(ResourceAckMessage{}, limits));
            if (message.ok() && message.value().advertisement.id.value() == kGammaPhysicalRigResource && !assigned) {
                assigned = true;
                reply(MessageType::Assign, encode_assign(AssignMessage{}, limits));
            }
        } else if (type == MessageType::AssignAck) {
            reply(MessageType::LifecycleAck, encode_lifecycle_ack(LifecycleAckMessage{}, limits));
        } else if (type == MessageType::Running) {
            LifecycleAckMessage cancelled;
            cancelled.code = ErrorCode::Cancelled;
            reply(MessageType::LifecycleAck, encode_lifecycle_ack(cancelled, limits));
            reply(MessageType::Shutdown, Result<std::vector<std::byte>>(std::vector<std::byte>{}));
        } else {
            break;
        }
    }
    if (connection.ok()) {
        connection.value().close();
    }
    agent_thread.join();
    LS_CHECK(assigned);
    LS_CHECK(!executed);
}

// --- durability -----------------------------------------------------------------

LS_TEST(contract_a_change_that_cannot_be_saved_is_not_acknowledged) {
    const ScratchDirectory scratch("unsaved");
    CoordinatorConfig config;
    config.state_path = scratch.file("state.lss");
    Served served(config);
    CoordinatorClient worker = served.connect();
    LS_CHECK(say_hello(worker).ok());
    LS_CHECK_EQ(advertise(worker, test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)), ErrorCode::Ok);
    block_saves(config.state_path);
    CoordinatorClient controller = served.connect();
    LS_CHECK_EQ(schedule(controller, 0x1, "unsaved").failure, ErrorCode::IoFailure);
    LS_CHECK_EQ(served.server.engine().accounting().active_placements, std::uint64_t{0});
    served.stop();
    LS_CHECK(!served.stopped.ok());
}

LS_TEST(contract_an_unreadable_state_is_not_a_first_start) {
    const ScratchDirectory scratch("unreadable");
    CoordinatorConfig config;
    config.state_path = scratch.file("state.lss");
    std::filesystem::create_directory(config.state_path);
    CoordinatorServer server;
    LS_CHECK(!server.start(config).ok());
    LS_CHECK(std::filesystem::is_directory(config.state_path));
}

LS_TEST(contract_a_port_in_use_is_refused_and_leaves_the_state_alone) {
    const ScratchDirectory scratch("port");
    CoordinatorConfig config;
    config.state_path = scratch.file("state.lss");
    std::uint64_t epoch = 0;
    {
        CoordinatorServer first;
        const Result<CoordinatorStatus> started = first.start(config);
        LS_CHECK(started.ok());
        epoch = started.ok() ? started.value().epoch.value() : 0;
    }
    Served running;
    config.port = running.server.port();
    CoordinatorServer second;
    LS_CHECK(!second.start(config).ok());
    const Result<DurableState> state = load_durable_state(config.state_path, Limits{});
    LS_CHECK(state.ok() && state.value().epoch.value() == epoch);
}

LS_TEST(contract_a_stopping_coordinator_places_nothing_new) {
    Served served;
    served.server.request_shutdown();
    LS_CHECK_EQ(served.server.engine()
                    .submit_request(
                        test::request_of(0x1, 0x2, {test::requirement_of(ResourceClass::Gpu, "gpu")}))
                    .code(),
                ErrorCode::ShuttingDown);
}
