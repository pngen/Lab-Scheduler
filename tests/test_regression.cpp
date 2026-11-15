#include <filesystem>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "lab_scheduler/cluster.hpp"
#include "lab_scheduler/engine.hpp"
#include "lab_scheduler/net.hpp"
#include "lab_scheduler/persistence.hpp"
#include "lab_scheduler/protocol.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using namespace lab_scheduler;

namespace {

constexpr std::uint64_t kWorker = 0x71;
constexpr std::uint64_t kBoot = 0x72;

std::set<std::uint64_t> selected_ids(const Decision& decision) {
    std::set<std::uint64_t> ids;
    for (const SelectedResource& selected : decision.placement.resources) {
        ids.insert(selected.resource.value());
    }
    return ids;
}

ResourceAdvertisement in_domain(ResourceAdvertisement advertisement, TopologyScope scope, const std::string& name) {
    TopologyDomain& domain =
        scope == TopologyScope::NumaDomain ? advertisement.topology.numa : advertisement.topology.root_complex;
    domain.id = topology_domain_from_name(name);
    domain.name = name;
    return advertisement;
}

ResourceRequirement dataset_requirement(std::uint64_t dataset, std::uint64_t version, std::uint32_t group) {
    ResourceRequirement requirement = test::requirement_of(ResourceClass::Dataset, "dataset");
    requirement.dataset = DatasetId::from_value(dataset);
    requirement.dataset_version = DatasetVersionId::from_value(version);
    requirement.affinity_group = group;
    return requirement;
}

std::size_t live_placements_of(const SchedulerEngine& engine, ScheduleRequestId request) {
    std::size_t live = 0;
    for (const PlacementRecord& placement : engine.list_placements()) {
        if (placement.request == request &&
            (placement.state == PlacementState::Reserved || placement.state == PlacementState::Assigned ||
             placement.state == PlacementState::Running)) {
            ++live;
        }
    }
    return live;
}

CompletionClaim completion_for(const Decision& decision, CoordinatorEpoch epoch) {
    CompletionClaim claim;
    claim.placement = decision.authority.placement;
    claim.placement_generation = decision.authority.placement_generation;
    claim.experiment = decision.authority.experiment;
    claim.experiment_generation = decision.authority.experiment_generation;
    claim.epoch = epoch;
    claim.worker_boot = decision.authority.worker_boot;
    for (const SelectedResource& selected : decision.authority.resources) {
        claim.resources.push_back(selected.resource);
        claim.resource_generations.push_back(selected.generation);
    }
    claim.detail = "regression completion";
    return claim;
}

struct ScratchFile {
    std::filesystem::path path{};

    explicit ScratchFile(const std::string& name) {
        path = std::filesystem::temp_directory_path() / name;
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }

    ~ScratchFile() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(path.string() + ".part", ignored);
    }
};

// A malformed frame makes the coordinator end this connection; the client's
// receive returns once the coordinator has closed its side.
void end_connection(CoordinatorClient& client) {
    const std::vector<std::byte> garbage(kFrameHeaderSize, std::byte{0x00});
    static_cast<void>(send_all(client.socket(), std::span<const std::byte>(garbage.data(), garbage.size())));
    std::vector<std::byte> storage;
    LS_CHECK(!client.receive(storage).ok());
    client.close();
}

}  // namespace

// --- interchangeable candidates ----------------------------------------------

LS_TEST(regression_identical_resources_fill_several_requirements_of_one_class) {
    SchedulerEngine engine;
    // Two identical accelerators advertised by one worker on one host.
    LS_CHECK(test::register_advertisements(engine, {test::gpu_resource(0x7101, kWorker, kBoot, "host-a", 1),
                                                    test::gpu_resource(0x7102, kWorker, kBoot, "host-a", 1)})
                 .ok());
    const ScheduleRequest request =
        test::request_of(0x7103, 0x7104,
                         {test::requirement_of(ResourceClass::Gpu, "first"),
                          test::requirement_of(ResourceClass::Gpu, "second")});
    const Result<Decision> decision = engine.submit_request(request);
    LS_CHECK(decision.ok());
    if (!decision.ok()) {
        return;
    }
    LS_CHECK_EQ(decision.value().outcome, DecisionOutcome::Placed);
    LS_CHECK(selected_ids(decision.value()) == (std::set<std::uint64_t>{0x7101, 0x7102}));
    LS_CHECK(engine.validate_invariants().all_ok());
}

LS_TEST(regression_identical_resources_keep_their_numa_domain_for_affinity) {
    SchedulerEngine engine;
    LS_CHECK(test::register_advertisements(
                 engine,
                 {in_domain(test::gpu_resource(0x7201, kWorker, kBoot, "host-a", 1), TopologyScope::NumaDomain,
                            "numa-0"),
                  in_domain(test::gpu_resource(0x7202, kWorker, kBoot, "host-a", 1), TopologyScope::NumaDomain,
                            "numa-1"),
                  in_domain(test::dataset_resource(0x7203, kWorker, kBoot, "host-a", 0x7f01, 0x7f02),
                            TopologyScope::NumaDomain, "numa-1")})
                 .ok());
    ResourceRequirement gpu = test::requirement_of(ResourceClass::Gpu, "gpu");
    gpu.affinity_group = 1;
    ScheduleRequest request = test::request_of(0x7204, 0x7205, {gpu, dataset_requirement(0x7f01, 0x7f02, 2)});
    AffinityConstraint affinity;
    affinity.group_a = 1;
    affinity.group_b = 2;
    affinity.scope = TopologyScope::NumaDomain;
    request.affinity.push_back(affinity);
    const Result<Decision> decision = engine.submit_request(request);
    LS_CHECK(decision.ok());
    if (!decision.ok()) {
        return;
    }
    LS_CHECK_EQ(decision.value().outcome, DecisionOutcome::Placed);
    LS_CHECK(selected_ids(decision.value()) == (std::set<std::uint64_t>{0x7202, 0x7203}));
}

LS_TEST(regression_identical_resources_keep_their_root_complex_for_anti_affinity) {
    SchedulerEngine engine;
    LS_CHECK(test::register_advertisements(
                 engine,
                 {in_domain(test::gpu_resource(0x7301, kWorker, kBoot, "host-a", 1), TopologyScope::RootComplex,
                            "rc-0"),
                  in_domain(test::gpu_resource(0x7302, kWorker, kBoot, "host-a", 1), TopologyScope::RootComplex,
                            "rc-1"),
                  in_domain(test::dataset_resource(0x7303, kWorker, kBoot, "host-a", 0x7f03, 0x7f04),
                            TopologyScope::RootComplex, "rc-0")})
                 .ok());
    ResourceRequirement gpu = test::requirement_of(ResourceClass::Gpu, "gpu");
    gpu.affinity_group = 1;
    ScheduleRequest request = test::request_of(0x7304, 0x7305, {gpu, dataset_requirement(0x7f03, 0x7f04, 2)});
    AntiAffinityConstraint anti;
    anti.group_a = 1;
    anti.group_b = 2;
    anti.scope = TopologyScope::RootComplex;
    request.anti_affinity.push_back(anti);
    const Result<Decision> decision = engine.submit_request(request);
    LS_CHECK(decision.ok());
    if (!decision.ok()) {
        return;
    }
    LS_CHECK_EQ(decision.value().outcome, DecisionOutcome::Placed);
    LS_CHECK(selected_ids(decision.value()) == (std::set<std::uint64_t>{0x7302, 0x7303}));
}

LS_TEST(regression_identical_datasets_keep_their_locality_evidence_for_ranking) {
    SchedulerEngine engine;
    // Two copies of one dataset version on one remote host: only the second
    // reports the version as locally present, which ranks it higher.
    ResourceAdvertisement without_local = test::dataset_resource(0x7402, 0x74b1, 0x74b2, "host-b", 0x7f05, 0x7f06);
    without_local.locality.local_dataset_versions.clear();
    LS_CHECK(test::register_advertisements(
                 engine, {test::gpu_resource(0x7401, 0x74a1, 0x74a2, "host-a", 1), without_local,
                          test::dataset_resource(0x7403, 0x74b1, 0x74b2, "host-b", 0x7f05, 0x7f06)})
                 .ok());
    const ScheduleRequest request = test::request_of(
        0x7404, 0x7405, {test::requirement_of(ResourceClass::Gpu, "gpu"), dataset_requirement(0x7f05, 0x7f06, 0)});
    const Result<Decision> decision = engine.submit_request(request);
    LS_CHECK(decision.ok());
    if (!decision.ok()) {
        return;
    }
    LS_CHECK_EQ(decision.value().outcome, DecisionOutcome::Placed);
    LS_CHECK(selected_ids(decision.value()) == (std::set<std::uint64_t>{0x7401, 0x7403}));
}

// --- reassignment and cancellation --------------------------------------------

LS_TEST(regression_a_revoked_placement_is_reassigned_at_most_once) {
    SchedulerEngine engine;
    LS_CHECK(engine.register_resource(test::gpu_resource(0x7501, kWorker, kBoot, "host-a", 4)).ok());
    const Result<Decision> placed = engine.submit_request(
        test::request_of(0x7502, 0x7503, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(placed.ok());
    if (!placed.ok()) {
        return;
    }
    const PlacementRecord& first = placed.value().placement;
    const CoordinatorEpoch epoch = engine.epoch();
    const Result<ReassignmentReport> reassigned =
        engine.reassign_placement(first.id, first.generation, epoch, "first reassignment");
    LS_CHECK(reassigned.ok() && reassigned.value().status.ok());

    // A retried reassignment of the same revoked placement must not schedule again.
    const Result<ReassignmentReport> retried =
        engine.reassign_placement(first.id, first.generation, epoch, "retried reassignment");
    LS_CHECK(!retried.ok());
    LS_CHECK_EQ(retried.code(), ErrorCode::StalePlacement);
    LS_CHECK_EQ(live_placements_of(engine, first.request), std::size_t{1});
    LS_CHECK_EQ(engine.accounting().active_reservations, std::uint64_t{1});
    LS_CHECK(engine.validate_invariants().all_ok());
}

LS_TEST(regression_reassignment_refuses_a_cancelled_request) {
    SchedulerEngine engine;
    LS_CHECK(test::register_advertisements(engine, {test::gpu_resource(0x7601, 0x76a1, 0x76a2, "host-a", 1),
                                                    test::gpu_resource(0x7602, 0x76b1, 0x76b2, "host-b", 1)})
                 .ok());
    const Result<Decision> placed = engine.submit_request(
        test::request_of(0x7603, 0x7604, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(placed.ok());
    if (!placed.ok()) {
        return;
    }
    const PlacementRecord& first = placed.value().placement;
    LS_CHECK(first.resources.size() == 1 && first.resources[0].resource.value() == 0x7601);
    // The worker holding the placement is lost, then the request is cancelled.
    LS_CHECK(engine.mark_worker_lost(WorkerId::from_value(0x76a1), WorkerBootId::from_value(0x76a2), "died")
                 .status.ok());
    LS_CHECK(engine.cancel_request(first.request, "no longer wanted").status.ok());

    const Result<ReassignmentReport> reassigned =
        engine.reassign_placement(first.id, first.generation, engine.epoch(), "late reassignment");
    LS_CHECK(!reassigned.ok());
    LS_CHECK_EQ(reassigned.code(), ErrorCode::Cancelled);
    LS_CHECK_EQ(live_placements_of(engine, first.request), std::size_t{0});
    const Result<StoredRequest> stored = engine.get_request(first.request);
    LS_CHECK(stored.ok() && stored.value().state == RequestState::Cancelled);
    LS_CHECK(engine.validate_invariants().all_ok());
}

LS_TEST(regression_reassignment_refuses_a_unit_that_already_holds_a_live_placement) {
    SchedulerEngine engine;
    LS_CHECK(test::register_advertisements(engine, {test::gpu_resource(0x7701, 0x77a1, 0x77a2, "host-a", 2),
                                                    test::gpu_resource(0x7702, 0x77b1, 0x77b2, "host-b", 2)})
                 .ok());
    const Result<Decision> placed = engine.submit_request(
        test::request_of(0x7703, 0x7704, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(placed.ok());
    if (!placed.ok()) {
        return;
    }
    const PlacementRecord& first = placed.value().placement;
    LS_CHECK(engine.mark_worker_lost(WorkerId::from_value(0x77a1), WorkerBootId::from_value(0x77a2), "died")
                 .status.ok());
    // Another request for the same scheduling unit takes the unit over.
    const Result<Decision> other = engine.submit_request(
        test::request_of(0x7705, 0x7704, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(other.ok() && other.value().outcome == DecisionOutcome::Placed);

    const Result<ReassignmentReport> reassigned =
        engine.reassign_placement(first.id, first.generation, engine.epoch(), "late reassignment");
    LS_CHECK(!reassigned.ok());
    LS_CHECK_EQ(reassigned.code(), ErrorCode::Busy);
    LS_CHECK_EQ(live_placements_of(engine, first.request), std::size_t{0});
    LS_CHECK(engine.validate_invariants().all_ok());
}

LS_TEST(regression_cancelling_a_finished_request_keeps_its_outcome) {
    SchedulerEngine engine;
    LS_CHECK(engine.register_resource(test::gpu_resource(0x7801, kWorker, kBoot, "host-a", 2)).ok());
    const Result<Decision> placed = engine.submit_request(
        test::request_of(0x7802, 0x7803, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(placed.ok());
    if (!placed.ok()) {
        return;
    }
    LS_CHECK(engine.report_completion(completion_for(placed.value(), engine.epoch())).accepted);
    const ScheduleRequestId request = placed.value().placement.request;

    const CancellationReport late = engine.cancel_request(request, "too late");
    LS_CHECK(!late.status.ok());
    const Result<StoredRequest> stored = engine.get_request(request);
    LS_CHECK(stored.ok() && stored.value().state == RequestState::Completed);

    // A second cancellation of a cancelled request is reported and changes nothing.
    const Result<Decision> waiting = engine.submit_request(
        test::request_of(0x7804, 0x7805, {test::requirement_of(ResourceClass::Simulator, "simulator")}));
    LS_CHECK(waiting.ok() && waiting.value().outcome == DecisionOutcome::NoPlacement);
    LS_CHECK(engine.cancel_request(ScheduleRequestId::from_value(0x7804), "cancel").status.ok());
    const CancellationReport again = engine.cancel_request(ScheduleRequestId::from_value(0x7804), "again");
    LS_CHECK_EQ(again.status.code, ErrorCode::Cancelled);
    const Result<StoredRequest> cancelled = engine.get_request(ScheduleRequestId::from_value(0x7804));
    LS_CHECK(cancelled.ok() && cancelled.value().state == RequestState::Cancelled);
}

// --- worker incarnations -----------------------------------------------------

LS_TEST(regression_a_superseded_incarnation_cannot_take_authority_back) {
    SchedulerEngine engine;
    const WorkerId worker = WorkerId::from_value(0x79a1);
    const WorkerBootId old_boot = WorkerBootId::from_value(0x79a2);
    const WorkerBootId new_boot = WorkerBootId::from_value(0x79a3);
    LS_CHECK(engine.register_resource(test::gpu_resource(0x7901, 0x79a1, 0x79a2, "host-a", 2)).ok());
    // The worker restarts: the new incarnation takes over and re-advertises.
    LS_CHECK(engine.worker_connected(worker, new_boot).status.ok());
    LS_CHECK(engine.publish_resource_state(test::gpu_resource(0x7901, 0x79a1, 0x79a3, "host-a", 2)).ok());
    const Result<Decision> placed = engine.submit_request(
        test::request_of(0x7902, 0x7903, {test::requirement_of(ResourceClass::Gpu, "gpu")}));
    LS_CHECK(placed.ok() && placed.value().outcome == DecisionOutcome::Placed);
    if (!placed.ok()) {
        return;
    }

    // Late traffic from the superseded incarnation changes nothing.
    LS_CHECK_EQ(engine.worker_connected(worker, old_boot).status.code, ErrorCode::StaleWorker);
    LS_CHECK_EQ(engine.publish_resource_state(test::gpu_resource(0x7901, 0x79a1, 0x79a2, "host-a", 2)).code(),
                ErrorCode::Unauthorized);
    LS_CHECK_EQ(engine.register_resource(test::gpu_resource(0x7904, 0x79a1, 0x79a2, "host-a", 2)).code(),
                ErrorCode::Unauthorized);

    const Result<PlacementRecord> placement = engine.get_placement(placed.value().placement.id);
    LS_CHECK(placement.ok() && placement.value().state == PlacementState::Reserved);
    const Result<ResourceRecord> resource = engine.get_resource(ResourceId::from_value(0x7901));
    LS_CHECK(resource.ok() && resource.value().boot == new_boot && resource.value().dynamic_authoritative);
    LS_CHECK_EQ(engine.accounting().active_reservations, std::uint64_t{1});
    LS_CHECK(engine.validate_invariants().all_ok());
}

LS_TEST(regression_a_lost_incarnation_cannot_return_with_the_same_boot) {
    SchedulerEngine engine;
    const WorkerId worker = WorkerId::from_value(0x7aa1);
    const WorkerBootId boot = WorkerBootId::from_value(0x7aa2);
    LS_CHECK(engine.register_resource(test::gpu_resource(0x7a01, 0x7aa1, 0x7aa2, "host-a", 2)).ok());
    LS_CHECK(engine.mark_worker_lost(worker, boot, "process died").status.ok());

    LS_CHECK_EQ(engine.publish_resource_state(test::gpu_resource(0x7a01, 0x7aa1, 0x7aa2, "host-a", 2)).code(),
                ErrorCode::Unauthorized);
    LS_CHECK_EQ(engine.worker_connected(worker, boot).status.code, ErrorCode::StaleWorker);
    const Result<ResourceRecord> lost = engine.get_resource(ResourceId::from_value(0x7a01));
    LS_CHECK(lost.ok() && !lost.value().dynamic_authoritative && lost.value().lifecycle == ResourceLifecycle::Lost);

    // A fresh incarnation is accepted.
    LS_CHECK(engine.worker_connected(worker, WorkerBootId::from_value(0x7aa3)).status.ok());
    const Result<ResourceRecord> fresh =
        engine.publish_resource_state(test::gpu_resource(0x7a01, 0x7aa1, 0x7aa3, "host-a", 2));
    LS_CHECK(fresh.ok() && fresh.value().dynamic_authoritative);
}

// --- coordinator server ------------------------------------------------------

LS_TEST(regression_a_retired_incarnation_is_not_admitted_as_a_worker) {
    static_cast<void>(network_runtime());
    CoordinatorServer server;
    CoordinatorConfig config;
    config.port = 0;
    config.persist_on_mutation = false;
    const Result<CoordinatorStatus> status = server.start(config);
    LS_CHECK(status.ok());
    if (!status.ok()) {
        return;
    }
    std::thread server_thread([&server]() { static_cast<void>(server.run()); });
    {
        Result<CoordinatorClient> worker = CoordinatorClient::connect(status.value().port);
        LS_CHECK(worker.ok());
        HelloMessage hello;
        hello.worker = WorkerId::from_value(0x7ba1);
        hello.boot = WorkerBootId::from_value(0x7ba2);
        hello.authority = "regression";
        HelloAckMessage ack;
        LS_CHECK(worker.ok() && worker.value().call_hello(hello, ack).ok());
        // The worker restarts with a new boot, retiring the first one.
        LS_CHECK(server.engine().worker_connected(hello.worker, WorkerBootId::from_value(0x7ba3)).status.ok());

        Result<CoordinatorClient> stale = CoordinatorClient::connect(status.value().port);
        LS_CHECK(stale.ok());
        LS_CHECK(stale.ok() && !stale.value().call_hello(hello, ack).ok());
    }
    server.request_shutdown();
    server_thread.join();
}

LS_TEST(regression_shutdown_closes_idle_client_connections) {
    static_cast<void>(network_runtime());
    CoordinatorServer server;
    CoordinatorConfig config;
    config.port = 0;
    config.persist_on_mutation = false;
    const Result<CoordinatorStatus> status = server.start(config);
    LS_CHECK(status.ok());
    if (!status.ok()) {
        return;
    }
    std::thread server_thread([&server]() { static_cast<void>(server.run()); });
    Result<CoordinatorClient> client = CoordinatorClient::connect(status.value().port);
    LS_CHECK(client.ok());
    std::string text;
    LS_CHECK(client.ok() && client.value().call_inspect("epoch", text).ok());
    // The client stays connected and idle while the coordinator shuts down.
    server.request_shutdown();
    server_thread.join();
    if (client.ok()) {
        client.value().close();
    }
}

LS_TEST(regression_connection_bound_is_enforced_and_finished_connections_are_reaped) {
    static_cast<void>(network_runtime());
    CoordinatorServer server;
    CoordinatorConfig config;
    config.port = 0;
    config.persist_on_mutation = false;
    config.max_connections = 2;
    const Result<CoordinatorStatus> status = server.start(config);
    LS_CHECK(status.ok());
    if (!status.ok()) {
        return;
    }
    std::thread server_thread([&server]() { static_cast<void>(server.run()); });
    std::string text;
    Result<CoordinatorClient> first = CoordinatorClient::connect(status.value().port);
    Result<CoordinatorClient> second = CoordinatorClient::connect(status.value().port);
    LS_CHECK(first.ok() && second.ok());
    if (first.ok() && second.ok()) {
        LS_CHECK(first.value().call_inspect("epoch", text).ok());
        LS_CHECK(second.value().call_inspect("epoch", text).ok());

        // A third connection is beyond the bound and is closed unserved.
        Result<CoordinatorClient> third = CoordinatorClient::connect(status.value().port);
        LS_CHECK(third.ok());
        LS_CHECK(third.ok() && !third.value().call_inspect("epoch", text).ok());

        end_connection(first.value());
        end_connection(second.value());
        // Finished connections free their slots: sequential connections keep
        // being served.
        for (int round = 0; round < 6; ++round) {
            Result<CoordinatorClient> next = CoordinatorClient::connect(status.value().port);
            LS_CHECK(next.ok());
            if (!next.ok()) {
                continue;
            }
            LS_CHECK(next.value().call_inspect("epoch", text).ok());
            end_connection(next.value());
        }
    }
    server.request_shutdown();
    server_thread.join();
}

LS_TEST(regression_startup_persists_the_advanced_epoch) {
    static_cast<void>(network_runtime());
    const ScratchFile file("lab-scheduler-regression-epoch.lss");
    CoordinatorConfig config;
    config.port = 0;
    config.persist_on_mutation = true;
    config.state_path = file.path.string();
    std::vector<std::uint64_t> epochs;
    // Each coordinator stops without a clean shutdown and without serving a
    // single mutation, as if its process were killed right after starting.
    for (int start = 0; start < 3; ++start) {
        CoordinatorServer server;
        const Result<CoordinatorStatus> status = server.start(config);
        LS_CHECK(status.ok());
        if (status.ok()) {
            epochs.push_back(status.value().epoch.value());
        }
    }
    LS_CHECK_EQ(epochs.size(), std::size_t{3});
    if (epochs.size() == 3) {
        LS_CHECK(epochs[1] > epochs[0]);
        LS_CHECK(epochs[2] > epochs[1]);
    }
}

LS_TEST(regression_concurrent_saves_never_persist_an_older_snapshot) {
    static_cast<void>(network_runtime());
    const ScratchFile file("lab-scheduler-regression-concurrent-saves.lss");
    CoordinatorServer server;
    CoordinatorConfig config;
    config.port = 0;
    config.persist_on_mutation = false;
    config.state_path = file.path.string();
    const Result<CoordinatorStatus> status = server.start(config);
    LS_CHECK(status.ok());
    if (!status.ok()) {
        return;
    }
    constexpr std::uint64_t kThreads = 8;
    for (std::uint64_t index = 0; index < kThreads; ++index) {
        LS_CHECK(server.engine()
                     .register_resource(test::gpu_resource(0x7c00 + index, 0x7d00 + index, 0x7e00 + index,
                                                           "host-save", 4))
                     .ok());
    }
    // Many short rounds: every round ends with all threads saving at once, and
    // the file is checked once every save has finished.
    for (int round = 0; round < 30; ++round) {
        std::vector<std::thread> threads;
        for (std::uint64_t index = 0; index < kThreads; ++index) {
            threads.emplace_back([&server, index]() {
                for (std::uint32_t step = 0; step < 2; ++step) {
                    ResourceAdvertisement advertisement = test::gpu_resource(
                        0x7c00 + index, 0x7d00 + index, 0x7e00 + index, "host-save", 4);
                    advertisement.current_occupancy = step % 2;
                    static_cast<void>(server.engine().publish_resource_state(advertisement));
                    static_cast<void>(server.save_state());
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        // Every save has finished: the file must hold the newest state.
        const Result<DurableState> durable = load_durable_state(file.path.string(), config.limits);
        LS_CHECK(durable.ok());
        if (!durable.ok()) {
            return;
        }
        for (const ResourceRecord& persisted : durable.value().resources) {
            const Result<ResourceRecord> current = server.engine().get_resource(persisted.id);
            LS_CHECK(current.ok() && current.value().generation == persisted.generation);
        }
    }
}
