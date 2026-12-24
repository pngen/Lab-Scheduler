// Documented contracts of the scheduler engine and its durable state.

#include <algorithm>
#include <filesystem>
#include <limits>
#include <set>
#include <string>
#include <vector>

#include "lab_scheduler/engine.hpp"
#include "lab_scheduler/persistence.hpp"
#include "lab_scheduler/process.hpp"
#include "lab_scheduler/protocol.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

using namespace lab_scheduler;

namespace {

constexpr std::uint64_t kWorker = 0x81;
constexpr std::uint64_t kBoot = 0x82;

ResourceRequirement gpu_requirement(const std::string& name = "gpu") {
    return test::requirement_of(ResourceClass::Gpu, name);
}

/// An engine with one worker's resources and a counter for request identities.
struct Lab {
    SchedulerEngine engine;
    std::uint64_t next = 0x9000;

    explicit Lab(const std::vector<ResourceAdvertisement>& resources, EngineConfig config = EngineConfig{})
        : engine(config) {
        const Status registered = test::register_advertisements(engine, resources);
        LS_CHECK_MESSAGE(registered.ok(), registered.to_string());
    }

    ScheduleRequest request(std::vector<ResourceRequirement> requirements) {
        ++next;
        return test::request_of(next, next + 0x10000, std::move(requirements));
    }

    /// Submits and returns the decision; a refused submission has no identity.
    Decision submit(const ScheduleRequest& wanted) {
        const Result<Decision> decision = engine.submit_request(wanted);
        return decision.ok() ? decision.value() : Decision{};
    }

    Decision place(std::vector<ResourceRequirement> requirements) { return submit(request(std::move(requirements))); }

    PlacementState state_of(const Decision& decision) const {
        const Result<PlacementRecord> placement = engine.get_placement(decision.placement.id);
        return placement.ok() ? placement.value().state : PlacementState::Lost;
    }
};

bool placed(const Decision& decision) { return !decision.id.is_null() && decision.outcome == DecisionOutcome::Placed; }

CompletionClaim completion_of(const Decision& decision, CoordinatorEpoch epoch) {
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
    return claim;
}

/// The state as the next coordinator would read it.
Result<DurableState> reload(const SchedulerEngine& engine, const Limits& limits = Limits{}) {
    const Result<std::vector<std::byte>> encoded = encode_durable_state(engine.export_state(), limits);
    if (!encoded.ok()) {
        return encoded.status();
    }
    Result<DurableState> decoded = decode_durable_state(encoded.value(), limits);
    if (decoded.ok()) {
        const Status valid = validate_durable_state(decoded.value());
        if (!valid.ok()) {
            return valid;
        }
    }
    return decoded;
}

struct ScratchDirectory {
    std::filesystem::path path{};

    explicit ScratchDirectory(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("lab-scheduler-contract-" + name + "-" +
                                                         std::to_string(current_process_id()))) {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
        std::filesystem::create_directories(path, ignored);
    }
    ~ScratchDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

}  // namespace

// --- whole placements ---------------------------------------------------------

LS_TEST(contract_eight_identical_accelerators_can_be_placed_together) {
    std::vector<ResourceAdvertisement> resources;
    std::vector<ResourceRequirement> requirements;
    for (std::uint64_t index = 0; index < 8; ++index) {
        resources.push_back(test::gpu_resource(0x100 + index, kWorker, kBoot, "host-a", 1));
        requirements.push_back(gpu_requirement("gpu-" + decimal_u64(index)));
    }
    Lab lab(resources);
    const Decision decision = lab.place(requirements);
    LS_CHECK_MESSAGE(placed(decision), decision.failure_detail);
    LS_CHECK_EQ(decision.placement.resources.size(), std::size_t{8});
}

LS_TEST(contract_members_of_one_group_can_be_kept_apart) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 1),
             test::gpu_resource(0x101, kWorker, kBoot, "host-a", 1),
             test::gpu_resource(0x102, 0x83, 0x84, "host-b", 1)});
    ResourceRequirement first = gpu_requirement("first");
    ResourceRequirement second = gpu_requirement("second");
    first.affinity_group = 1;
    second.affinity_group = 1;
    ScheduleRequest request = lab.request({first, second});
    AntiAffinityConstraint apart;
    apart.group_a = 1;
    apart.group_b = 1;
    request.anti_affinity.push_back(apart);
    const Decision decision = lab.submit(request);
    LS_CHECK_MESSAGE(placed(decision), decision.failure_detail);
    LS_CHECK(placed(decision) && !(decision.placement.resources[0].worker == decision.placement.resources[1].worker));
}

LS_TEST(contract_affinity_is_found_among_many_hosts) {
    std::vector<ResourceAdvertisement> resources;
    std::vector<ResourceRequirement> requirements;
    for (std::uint64_t host = 0; host < 40; ++host) {
        const std::string name = "host-" + decimal_u64(host);
        // The identities of the second and later resources run the other way.
        resources.push_back(test::gpu_resource(0x100 + host, 0x1000 + host, 0x2000 + host, name, 1));
        resources.push_back(test::dataset_resource(0x200 + 39 - host, 0x1000 + host, 0x2000 + host, name, 0x5, 0x6));
        resources.push_back(test::simulator_resource(0x300 + 39 - host, 0x1000 + host, 0x2000 + host, name, 0x7, "1"));
        resources.push_back(
            test::model_resource(0x400 + 39 - host, 0x1000 + host, 0x2000 + host, name, 0x8, "1", true));
    }
    requirements = {gpu_requirement(), test::requirement_of(ResourceClass::Dataset, "dataset"),
                    test::requirement_of(ResourceClass::Simulator, "simulator"),
                    test::requirement_of(ResourceClass::Model, "model")};
    for (ResourceRequirement& requirement : requirements) {
        requirement.affinity_group = 1;
    }
    Lab lab(resources);
    ScheduleRequest request = lab.request(requirements);
    AffinityConstraint together;
    together.group_a = 1;
    together.group_b = 1;
    request.affinity.push_back(together);
    const Decision decision = lab.submit(request);
    LS_CHECK_MESSAGE(placed(decision), decision.failure_detail);
}

LS_TEST(contract_experiment_anti_affinity_concerns_its_own_generation) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    ScheduleRequest first = lab.request({gpu_requirement()});
    LS_CHECK(placed(lab.submit(first)));
    ScheduleRequest second = lab.request({gpu_requirement()});
    second.experiment = first.experiment;
    second.experiment_generation = ExperimentGeneration::from_value(2);
    second.experiment_anti_affinity = true;
    LS_CHECK(placed(lab.submit(second)));
    ScheduleRequest third = lab.request({gpu_requirement()});
    third.experiment = first.experiment;
    third.experiment_generation = ExperimentGeneration::from_value(2);
    third.trial = TrialId::from_value(3);
    third.experiment_anti_affinity = true;
    LS_CHECK(!placed(lab.submit(third)));
}

// --- hard constraints ---------------------------------------------------------

LS_TEST(contract_a_request_without_a_tenant_cannot_use_a_tenant_resource) {
    ResourceAdvertisement owned = test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2);
    owned.tenant = "test-tenant";
    Lab lab({owned});
    ScheduleRequest anonymous = lab.request({gpu_requirement()});
    anonymous.tenant.clear();
    LS_CHECK_EQ(lab.submit(anonymous).failure, ErrorCode::TenantViolation);
    LS_CHECK(placed(lab.place({gpu_requirement()})));
}

LS_TEST(contract_an_exclusive_claim_still_needs_its_slots) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)});
    ResourceRequirement large = gpu_requirement();
    large.require_exclusive = true;
    large.min_slots = 8;
    LS_CHECK_EQ(lab.place({large}).failure, ErrorCode::CapacityExhausted);
}

LS_TEST(contract_the_named_accelerator_holds_the_memory) {
    ResourceAdvertisement pair = test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2);
    AcceleratorAttachment small = pair.accelerators.front();
    small.id = AcceleratorId::from_value(0x999);
    small.memory_bytes = 1024;
    pair.accelerators.push_back(small);
    Lab lab({pair});
    ResourceRequirement requirement = gpu_requirement();
    requirement.min_memory_bytes = 1ull << 30;
    requirement.accelerator = small.id;
    LS_CHECK_EQ(lab.place({requirement}).failure, ErrorCode::CapacityExhausted);
    requirement.accelerator = AcceleratorId::from_value(0x200);
    LS_CHECK(placed(lab.place({requirement})));
}

LS_TEST(contract_a_constraint_the_class_cannot_carry_is_not_ignored) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    ResourceRequirement model = gpu_requirement();
    model.model_version = "9.9";
    LS_CHECK_EQ(lab.place({model}).failure, ErrorCode::Unsupported);
    ResourceRequirement dataset = gpu_requirement();
    dataset.dataset_version = DatasetVersionId::from_value(0x77);
    LS_CHECK_EQ(lab.place({dataset}).failure, ErrorCode::Unsupported);
    ResourceRequirement environment = gpu_requirement();
    environment.environment_digest = "sha256:absent";
    LS_CHECK_EQ(lab.place({environment}).failure, ErrorCode::Unsupported);
}

LS_TEST(contract_a_physical_environment_is_checked_for_its_digest) {
    Lab lab({test::physical_rig_resource(0x100, kWorker, kBoot, "host-a", 0x55)});
    ResourceRequirement rig = test::requirement_of(ResourceClass::PhysicalEnvironment, "rig");
    rig.environment_digest = "sha256:absent";
    LS_CHECK_EQ(lab.place({rig}).failure, ErrorCode::EnvironmentUnavailable);
}

LS_TEST(contract_a_simulator_serves_its_sessions_only) {
    ResourceAdvertisement simulator = test::simulator_resource(0x100, kWorker, kBoot, "host-a", 0x7, "1");
    simulator.capacity.slots = 8;
    Lab lab({simulator});
    const ResourceRequirement requirement = test::requirement_of(ResourceClass::Simulator, "simulator");
    LS_CHECK(placed(lab.place({requirement})));
    const Decision second = lab.place({requirement});
    LS_CHECK(placed(second));
    LS_CHECK_EQ(lab.place({requirement}).failure, ErrorCode::CapacityExhausted);
    LS_CHECK(lab.engine.report_completion(completion_of(second, lab.engine.epoch())).accepted);
    LS_CHECK(placed(lab.place({requirement})));
}

LS_TEST(contract_very_large_memory_is_ranked_by_its_surplus) {
    ResourceAdvertisement fitting = test::gpu_resource(0x101, kWorker, kBoot, "host-a", 1);
    fitting.accelerators.front().memory_bytes = 1ull << 30;
    ResourceAdvertisement huge = test::gpu_resource(0x100, kWorker, kBoot, "host-a", 1);
    // The surplus times the fixed point unit wraps to a small number here.
    huge.accelerators.front().memory_bytes = (1ull << 30) + (std::numeric_limits<std::uint64_t>::max() / 1000000 + 1);
    Lab lab({fitting, huge});
    ResourceRequirement requirement = gpu_requirement();
    requirement.min_memory_bytes = 1ull << 30;
    const Decision decision = lab.place({requirement});
    LS_CHECK(placed(decision));
    LS_CHECK(placed(decision) && decision.placement.resources[0].resource.value() == 0x101);
}

// --- resources ----------------------------------------------------------------

LS_TEST(contract_a_shared_resource_in_use_cannot_become_exclusive) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    LS_CHECK(placed(lab.place({gpu_requirement()})));
    LS_CHECK(placed(lab.place({gpu_requirement()})));
    LS_CHECK(!lab.engine.publish_resource_state(test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4, true)).ok());
    ResourceAdvertisement fewer_sessions = test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4);
    fewer_sessions.capacity.max_sessions = 1;
    LS_CHECK(!lab.engine.publish_resource_state(fewer_sessions).ok());
    LS_CHECK(lab.engine.validate_invariants().all_ok());
}

LS_TEST(contract_a_refused_publication_does_not_displace_the_worker) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    const Decision running = lab.place({gpu_requirement()});
    ResourceAdvertisement other_class = test::dataset_resource(0x100, kWorker, 0x99, "host-a", 0x5, 0x6);
    LS_CHECK_EQ(lab.engine.publish_resource_state(other_class).code(), ErrorCode::InvalidArgument);
    LS_CHECK_EQ(lab.state_of(running), PlacementState::Reserved);
}

LS_TEST(contract_repeated_list_entries_do_not_make_the_state_unreadable) {
    ResourceAdvertisement gpu = test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2);
    gpu.labels = {"b", "a", "b"};
    gpu.locality.local_dataset_versions = {DatasetVersionId::from_value(5), DatasetVersionId::from_value(5)};
    ResourceAdvertisement simulator = test::simulator_resource(0x101, kWorker, kBoot, "host-a", 0x7, "1");
    simulator.simulator->scenarios = {"steady", "burst", "steady"};
    Lab lab({gpu, simulator});
    const Result<DurableState> loaded = reload(lab.engine);
    LS_CHECK_MESSAGE(loaded.ok(), loaded.message());
}

// --- lifecycle ----------------------------------------------------------------

LS_TEST(contract_a_refused_reassignment_leaves_the_placement_running) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    ScheduleRequest fixed = lab.request({gpu_requirement()});
    fixed.max_reassignments = 0;
    const Decision decision = lab.submit(fixed);
    LS_CHECK(placed(decision));
    LS_CHECK(!lab.engine
                  .reassign_placement(decision.placement.id, decision.placement.generation, lab.engine.epoch(), "move")
                  .ok());
    LS_CHECK_EQ(lab.state_of(decision), PlacementState::Reserved);
}

LS_TEST(contract_a_reassignment_during_shutdown_is_refused) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    const Decision decision = lab.place({gpu_requirement()});
    LS_CHECK(lab.engine.begin_shutdown().ok());
    LS_CHECK_EQ(
        lab.engine.reassign_placement(decision.placement.id, decision.placement.generation, lab.engine.epoch(), "move")
            .code(),
        ErrorCode::ShuttingDown);
    LS_CHECK_EQ(lab.state_of(decision), PlacementState::Reserved);
}

LS_TEST(contract_a_refused_submission_leaves_no_request_behind) {
    EngineConfig config;
    config.limits.max_active_placements = 1;
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)}, config);
    const Decision first = lab.place({gpu_requirement()});
    LS_CHECK(placed(first));
    const ScheduleRequest second = lab.request({gpu_requirement()});
    LS_CHECK_EQ(lab.engine.submit_request(second).code(), ErrorCode::ResourceExhausted);
    LS_CHECK(lab.engine.report_completion(completion_of(first, lab.engine.epoch())).accepted);
    LS_CHECK(placed(lab.submit(second)));
}

LS_TEST(contract_a_completion_proves_its_whole_authority) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    const Decision decision = lab.place({gpu_requirement()});
    const CoordinatorEpoch epoch = lab.engine.epoch();
    CompletionClaim without_boot = completion_of(decision, epoch);
    without_boot.worker_boot = WorkerBootId{};
    LS_CHECK_EQ(lab.engine.report_completion(without_boot).status.code, ErrorCode::StaleWorker);
    CompletionClaim without_resources = completion_of(decision, epoch);
    without_resources.resources.clear();
    without_resources.resource_generations.clear();
    LS_CHECK_EQ(lab.engine.report_completion(without_resources).status.code, ErrorCode::Unauthorized);
    LS_CHECK_EQ(lab.engine
                    .mark_running(decision.placement.id, decision.placement.generation, epoch, WorkerBootId{})
                    .code(),
                ErrorCode::StaleWorker);
}

LS_TEST(contract_a_generation_belongs_to_the_resource_named_beside_it) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4),
             test::dataset_resource(0x101, kWorker, kBoot, "host-a", 0x5, 0x6)});
    // One of the two resources has published once more than the other.
    LS_CHECK(lab.engine.publish_resource_state(test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)).ok());
    const Decision decision =
        lab.place({gpu_requirement(), test::requirement_of(ResourceClass::Dataset, "dataset")});
    LS_CHECK(placed(decision));
    CompletionClaim claim = completion_of(decision, lab.engine.epoch());
    std::reverse(claim.resources.begin(), claim.resources.end());
    std::reverse(claim.resource_generations.begin(), claim.resource_generations.end());
    const CompletionOutcome outcome = lab.engine.report_completion(claim);
    LS_CHECK_MESSAGE(outcome.accepted, outcome.status.to_string());
}

LS_TEST(contract_waived_evidence_is_not_an_invariant_violation) {
    SchedulerEngine origin;
    LS_CHECK(origin.register_resource(test::gpu_resource(0x100, kWorker, kBoot, "host-a", 2)).ok());
    SchedulerEngine engine;
    LS_CHECK(engine.import_state(origin.export_state()).ok());
    ResourceRequirement relaxed = gpu_requirement();
    relaxed.require_current_evidence = false;
    const Result<Decision> decision = engine.submit_request(test::request_of(0x1, 0x2, {relaxed}));
    LS_CHECK(decision.ok() && decision.value().outcome == DecisionOutcome::Placed);
    LS_CHECK(engine.validate_invariants().all_ok());
}

// --- durable state and recovery -------------------------------------------------

LS_TEST(contract_long_diagnostic_texts_do_not_make_the_state_unreadable) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    // The recorded reason contains the whole name of the requirement.
    ResourceRequirement absent = test::requirement_of(ResourceClass::Simulator, std::string(256, 'n'));
    LS_CHECK_EQ(lab.place({absent}).outcome, DecisionOutcome::NoPlacement);
    const Result<DurableState> after_refusal = reload(lab.engine);
    LS_CHECK_MESSAGE(after_refusal.ok(), after_refusal.message());
    const Decision decision = lab.place({gpu_requirement()});
    CompletionClaim claim = completion_of(decision, lab.engine.epoch());
    claim.detail = std::string(1000, 'd');
    LS_CHECK(lab.engine.report_completion(claim).accepted);
    LS_CHECK(reload(lab.engine).ok());
}

LS_TEST(contract_a_long_failure_detail_reaches_the_caller) {
    DecisionMessage message;
    message.failure_detail = std::string(400, 'x');
    const Result<std::vector<std::byte>> encoded = encode_decision(message, Limits{});
    LS_CHECK(encoded.ok() && decode_decision(encoded.value(), Limits{}).ok());
}

LS_TEST(contract_list_order_of_a_request_does_not_matter_on_the_wire) {
    ScheduleMessage message;
    ResourceRequirement gpu = gpu_requirement();
    gpu.allowlist = {ResourceId::from_value(2), ResourceId::from_value(1)};
    message.request = test::request_of(0x1, 0x2, {gpu});
    const Result<std::vector<std::byte>> encoded = encode_schedule(message, Limits{});
    LS_CHECK(encoded.ok() && decode_schedule(encoded.value(), Limits{}).ok());
}

LS_TEST(contract_a_state_beyond_the_bound_is_refused_before_it_replaces_the_file) {
    const ScratchDirectory scratch("bound");
    const std::string path = (scratch.path / "state.lss").string();
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    LS_CHECK(save_durable_state(lab.engine.export_state(), path, Limits{}).ok());
    Limits small;
    small.max_persistence_bytes = 64;
    LS_CHECK(!save_durable_state(lab.engine.export_state(), path, small).ok());
    LS_CHECK(load_durable_state(path, Limits{}).ok());
}

LS_TEST(contract_a_failed_replacement_keeps_what_was_there) {
    const ScratchDirectory scratch("replace");
    // An empty directory in place of the file: it can be removed, not replaced.
    const std::filesystem::path target = scratch.path / "state.lss";
    std::filesystem::create_directory(target);
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    LS_CHECK(!save_durable_state(lab.engine.export_state(), target.string(), Limits{}).ok());
    LS_CHECK(std::filesystem::is_directory(target));
}

LS_TEST(contract_a_lost_incarnation_stays_retired_after_a_restart) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    const WorkerId worker = WorkerId::from_value(kWorker);
    LS_CHECK(lab.engine.mark_worker_lost(worker, WorkerBootId::from_value(kBoot), "died").status.ok());
    const Result<DurableState> durable = reload(lab.engine);
    LS_CHECK(durable.ok());
    SchedulerEngine recovered;
    LS_CHECK(durable.ok() && recovered.import_state(durable.value()).ok());
    LS_CHECK_EQ(recovered.worker_connected(worker, WorkerBootId::from_value(kBoot)).status.code,
                ErrorCode::StaleWorker);
    LS_CHECK(!recovered.publish_resource_state(test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)).ok());
    LS_CHECK(recovered.publish_resource_state(test::gpu_resource(0x100, kWorker, 0x99, "host-a", 4)).ok());
}

LS_TEST(contract_a_superseded_incarnation_stays_retired_after_a_restart) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    const WorkerId worker = WorkerId::from_value(kWorker);
    LS_CHECK(lab.engine.publish_resource_state(test::gpu_resource(0x100, kWorker, 0x99, "host-a", 4)).ok());
    const Result<DurableState> durable = reload(lab.engine);
    LS_CHECK(durable.ok());
    SchedulerEngine recovered;
    LS_CHECK(durable.ok() && recovered.import_state(durable.value()).ok());
    LS_CHECK_EQ(recovered.worker_connected(worker, WorkerBootId::from_value(kBoot)).status.code,
                ErrorCode::StaleWorker);
    LS_CHECK(recovered.worker_connected(worker, WorkerBootId::from_value(0x99)).status.ok());
}

LS_TEST(contract_a_callers_identity_does_not_use_up_the_generated_ones) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    ScheduleRequest largest = lab.request({gpu_requirement()});
    largest.id = ScheduleRequestId::from_value(std::numeric_limits<std::uint64_t>::max());
    const Decision before = lab.submit(largest);
    LS_CHECK(placed(before));
    SchedulerEngine recovered;
    LS_CHECK(recovered.import_state(lab.engine.export_state()).ok());
    LS_CHECK(recovered.publish_resource_state(test::gpu_resource(0x100, kWorker, 0x99, "host-a", 4)).ok());
    std::set<std::uint64_t> placements{before.placement.id.value()};
    for (std::uint64_t index = 0; index < 4; ++index) {
        const Result<Decision> after =
            recovered.submit_request(test::request_of(0x1 + index, 0x20 + index, {gpu_requirement()}));
        LS_CHECK(after.ok() && after.value().outcome == DecisionOutcome::Placed);
        LS_CHECK(after.ok() && !after.value().placement.id.is_null());
        LS_CHECK(after.ok() && placements.insert(after.value().placement.id.value()).second);
    }
    LS_CHECK_EQ(recovered.list_placements().size(), std::size_t{5});
}

LS_TEST(contract_transition_counters_continue_after_a_restart) {
    Lab lab({test::gpu_resource(0x100, kWorker, kBoot, "host-a", 4)});
    std::uint64_t last = 0;
    for (int index = 0; index < 3; ++index) {
        const Decision decision = lab.place({gpu_requirement()});
        LS_CHECK(lab.engine.report_completion(completion_of(decision, lab.engine.epoch())).accepted);
        last = lab.engine.get_placement(decision.placement.id).value().transition_sequence;
    }
    SchedulerEngine recovered;
    LS_CHECK(recovered.import_state(lab.engine.export_state()).ok());
    LS_CHECK(recovered.publish_resource_state(test::gpu_resource(0x100, kWorker, 0x99, "host-a", 4)).ok());
    const Result<Decision> after = recovered.submit_request(test::request_of(0x1, 0x2, {gpu_requirement()}));
    LS_CHECK(after.ok() && after.value().placement.transition_sequence > last);
}

LS_TEST(contract_an_epoch_without_successor_is_refused) {
    DurableState state;
    state.format_version = 1;
    state.epoch = CoordinatorEpoch::from_value(std::numeric_limits<std::uint64_t>::max());
    SchedulerEngine engine;
    LS_CHECK(!engine.import_state(state).ok());
}
