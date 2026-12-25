// The documented promises of the pure engine, the evidence, and the explanation.
#include <algorithm>
#include <cstddef>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "framework.hpp"
#include "oversub/engine.hpp"
#include "testutil.hpp"

using namespace oversub;
using namespace otest;

namespace {

ServiceClassRef eligible_class(u64 id) {
  ServiceClassRef cls;
  cls.id = ServiceClassId(id);
  cls.name = "class-" + std::to_string(id);
  cls.oversubscription_eligible = true;
  return cls;
}

const CorrectiveIntent* find_intent(const EvaluationResult& result, CorrectiveKind kind, CorrectiveTarget target) {
  for (const auto& intent : result.intents) {
    if (intent.kind == kind && intent.target == target) return &intent;
  }
  return nullptr;
}

u64 amount_of(const EvaluationResult& result, CorrectiveKind kind, CorrectiveTarget target) {
  const CorrectiveIntent* intent = find_intent(result, kind, target);
  return intent != nullptr ? intent->amount_units : 0;
}

u64 amount_for_class(const EvaluationResult& result, CorrectiveKind kind, u64 service_class) {
  for (const auto& intent : result.intents) {
    if (intent.kind == kind && intent.target == CorrectiveTarget::ServiceClass &&
        intent.service_class == ServiceClassId(service_class)) {
      return intent.amount_units;
    }
  }
  return 0;
}

u64 pick(std::mt19937_64& random, u64 low, u64 high) { return low + random() % (high - low + 1); }

// Takes up to `amount` committed units away from the records that match.
template <typename Match>
void reduce_records(Scenario& scenario, u64 amount, Match match) {
  for (auto& record : scenario.admissions.records) {
    if (amount == 0) return;
    if (record.kind == DemandKind::Guaranteed || !match(record)) continue;
    const u64 taken = std::min(amount, record.committed_capacity);
    record.committed_capacity -= taken;
    amount -= taken;
  }
}

// Does exactly what the corrective intent of a reduction asks for.
void apply_reductions(Scenario& scenario, const EvaluationResult& result) {
  const auto committed = [&scenario] {
    u64 total = 0;
    for (const auto& record : scenario.admissions.records) {
      if (record.kind != DemandKind::Guaranteed) total += record.committed_capacity;
    }
    return total;
  };
  const u64 before = committed();
  u64 domain_amount = 0;
  for (const auto& intent : result.intents) {
    if (intent.kind == CorrectiveKind::ReduceBurstPool) {
      reduce_records(scenario, intent.amount_units,
                     [](const DemandRecord& record) { return record.kind == DemandKind::Burst; });
    }
    if (intent.kind != CorrectiveKind::ReduceContingentAdmissionBudget) continue;
    if (intent.target == CorrectiveTarget::Domain) domain_amount = intent.amount_units;
    if (intent.target == CorrectiveTarget::Resource) {
      reduce_records(scenario, intent.amount_units,
                     [&intent](const DemandRecord& record) { return record.resource == intent.resource; });
    }
    if (intent.target == CorrectiveTarget::ServiceClass) {
      reduce_records(scenario, intent.amount_units,
                     [&intent](const DemandRecord& record) { return record.service_class == intent.service_class; });
    }
  }
  const u64 done = before - committed();
  if (domain_amount > done) {
    reduce_records(scenario, domain_amount - done, [](const DemandRecord&) { return true; });
  }
}

Scenario random_scenario(std::mt19937_64& random) {
  const u32 resources = static_cast<u32>(pick(random, 1, 5));
  Scenario scenario = Scenario::make(resources, 1000, Ratio{pick(random, 2, 7), 2});
  scenario.policy.limits.max_corrective_intents = 64;
  scenario.policy.service_classes.push_back(eligible_class(3));
  scenario.policy.service_classes.back().has_contingent_share_cap = pick(random, 0, 1) != 0;
  scenario.policy.service_classes.back().contingent_share_cap_ppm = pick(random, 200000, 900000);
  scenario.policy.risk_budget.max_exposure_ppm = pick(random, 0, 3000000);
  scenario.domain().has_degraded_ratio_cap = pick(random, 0, 1) != 0;
  scenario.domain().emergency_reserve_units = pick(random, 0, 300);
  scenario.domain().min_protected_headroom_units = pick(random, 0, 200);
  scenario.domain().burst_pool_enabled = pick(random, 0, 1) != 0;
  if (scenario.domain().burst_pool_enabled) scenario.domain().burst_pool_cap_units = pick(random, 1, 600);
  for (u32 i = 0; i < resources; ++i) {
    auto& capacity = scenario.capacity.resources[i];
    capacity.usable_capacity = pick(random, 500, 1000);
    if (pick(random, 0, 7) == 0) {
      capacity.health = ResourceHealth::Degraded;
      capacity.degraded_capacity_ppm = pick(random, 400000, 1000000);
    }
    scenario.add_guarantee(ResourceId(i + 1), ServiceClassId(1), pick(random, 0, 200));
  }
  scenario.mirror_guarantees();
  for (u32 i = 0; i < resources; ++i) {
    scenario.add_demand(ResourceId(i + 1), ServiceClassId(2), DemandKind::Contingent, pick(random, 0, 500));
    scenario.add_demand(ResourceId(i + 1), ServiceClassId(3), DemandKind::Contingent, pick(random, 0, 300));
    scenario.add_demand(ResourceId(i + 1), ServiceClassId(2), DemandKind::Burst, pick(random, 0, 200));
  }
  scenario.stamp(0);
  return scenario;
}

}  // namespace

TEST(contract_engine_undefined_health_is_unknown_health) {
  Scenario scenario = Scenario::make(2, 1000, Ratio{2, 1}, 0);
  scenario.capacity.resources[1].health = static_cast<ResourceHealth>(9);
  scenario.stamp(0);
  CHECK(!validate_capacity_snapshot(scenario.capacity).ok());
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::Unknown);
  CHECK_EQ(result.reason, ReasonCode::ResourceHealthUnknown);
  CHECK(!result.new_oversubscription_authorized);
}

TEST(contract_engine_demand_of_an_undefined_kind_is_not_ignored) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
  scenario.add_demand(ResourceId(1), ServiceClassId(2), static_cast<DemandKind>(7), 5000);
  scenario.stamp(0);
  CHECK(!validate_admission_snapshot(scenario.admissions).ok());
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::ConflictingInput);
  CHECK_EQ(result.reason, ReasonCode::AdmissionKindConflict);
  CHECK_EQ(result.authorized_increment_units, u64{0});
}

TEST(contract_engine_impossible_capacity_grants_nothing) {
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
    scenario.capacity.resources[0].usable_capacity = 5000;
    scenario.stamp(0);
    const EvaluationResult result = evaluate_scenario(scenario, 0);
    CHECK_EQ(result.outcome, Outcome::ConflictingInput);
    CHECK_EQ(result.reason, ReasonCode::ResourceUsableExceedsPhysical);
  }
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
    scenario.capacity.resources[0].health = ResourceHealth::Degraded;
    scenario.capacity.resources[0].degraded_capacity_ppm = 3 * kPpmScale;
    scenario.stamp(0);
    const EvaluationResult result = evaluate_scenario(scenario, 0);
    CHECK_EQ(result.outcome, Outcome::ConflictingInput);
    CHECK_EQ(result.reason, ReasonCode::ResourceCapacityInvalid);
  }
}

TEST(contract_engine_commitments_inside_the_emergency_reserve_must_be_reduced) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
  scenario.policy.thresholds.emergency_overage_ppm = 500000;
  scenario.domain().emergency_reserve_units = 500;
  scenario.mirror_guarantees();
  // ceiling 2000, protected 100 + 500, so 1400 contingent units are legal.
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 1700);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.accounting.contingent_ceiling, u64{1400});
  CHECK_EQ(result.outcome, Outcome::ReductionRequired);
  CHECK_EQ(result.accounting.overage, u64{300});
  CHECK_EQ(amount_of(result, CorrectiveKind::ReduceContingentAdmissionBudget, CorrectiveTarget::Domain), u64{300});
  apply_reductions(scenario, result);
  scenario.stamp(0);
  CHECK_EQ(evaluate_scenario(scenario, 0).outcome, Outcome::AtLimit);
}

TEST(contract_engine_reports_the_demand_of_every_resource) {
  Scenario scenario = Scenario::make(2, 1000, Ratio{2, 1}, 200);
  scenario.mirror_guarantees();
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 700);
  scenario.add_demand(ResourceId(2), ServiceClassId(2), DemandKind::Contingent, 50);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  REQUIRE(result.resources.size() == 2);
  CHECK_EQ(result.resources[0].contingent_committed, u64{700});
  CHECK_EQ(result.resources[0].contingent_free, u64{1100});
  CHECK_EQ(result.resources[1].contingent_committed, u64{50});
  CHECK_EQ(result.resources[1].contingent_free, u64{1750});
}

TEST(contract_engine_a_resource_above_its_ceiling_is_not_within_policy) {
  Scenario scenario = Scenario::make(3, 1000, Ratio{2, 1}, 0);
  // The domain may hold 6000, but no single resource more than 2000.
  scenario.add_demand(ResourceId(2), ServiceClassId(2), DemandKind::Contingent, 5000);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::ReductionRequired);
  CHECK(!result.new_oversubscription_authorized);
  CHECK_EQ(result.accounting.binding_constraint, Constraint::ConfiguredRatio);
  const CorrectiveIntent* intent =
      find_intent(result, CorrectiveKind::ReduceContingentAdmissionBudget, CorrectiveTarget::Resource);
  REQUIRE(intent != nullptr);
  CHECK_EQ(intent->resource.value(), u64{2});
  CHECK_EQ(intent->amount_units, u64{3000});
}

TEST(contract_engine_the_increment_fits_into_the_resources) {
  // One unit at 3:2 is a ceiling of one unit per resource, although the domain
  // total rounds to three.
  Scenario scenario = Scenario::make(2, 1, Ratio{3, 2}, 0);
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 1);
  scenario.add_demand(ResourceId(2), ServiceClassId(2), DemandKind::Contingent, 1);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  u64 free_units = 0;
  for (const auto& resource : result.resources) free_units += resource.contingent_free;
  CHECK_EQ(free_units, u64{0});
  CHECK_EQ(result.authorized_increment_units, u64{0});
  CHECK_EQ(result.outcome, Outcome::AtLimit);
}

TEST(contract_engine_names_the_constraint_that_binds) {
  const auto binding = [](Scenario scenario) {
    scenario.stamp(0);
    return evaluate_scenario(scenario, 0).accounting.binding_constraint;
  };
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
    scenario.domain().min_protected_headroom_units = 950;
    CHECK_EQ(binding(scenario), Constraint::MinimumProtectedHeadroom);
  }
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
    scenario.domain().emergency_reserve_units = 950;
    CHECK_EQ(binding(scenario), Constraint::EmergencyReserve);
  }
  {
    CHECK_EQ(binding(Scenario::make(1, 1000, Ratio{2, 1}, 1100)), Constraint::GuaranteeProtectionFloor);
  }
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
    scenario.add_demand(ResourceId(1), ServiceClassId(1), DemandKind::Contingent, 10);
    CHECK_EQ(binding(scenario), Constraint::ServiceClassExclusion);
  }
  {
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
    scenario.domain().burst_pool_enabled = true;
    scenario.domain().burst_pool_cap_units = 10;
    scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Burst, 11);
    CHECK_EQ(binding(scenario), Constraint::BurstPoolCap);
  }
  {
    // The risk budget bounds the domain; the resource itself is bounded by the ratio.
    Scenario scenario = Scenario::make(2, 1000, Ratio{2, 1}, 0);
    scenario.policy.risk_budget.max_exposure_ppm = 100000;
    scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 2300);
    scenario.stamp(0);
    const EvaluationResult result = evaluate_scenario(scenario, 0);
    CHECK_EQ(result.accounting.binding_constraint, Constraint::RiskBudgetExposurePpm);
    REQUIRE(result.resources.size() == 2);
    CHECK_EQ(result.resources[0].binding_constraint, Constraint::ConfiguredRatio);
  }
}

TEST(contract_engine_requested_capacity_covers_the_protected_floor) {
  {
    // The first resource lacks 1000 units, although the domain total lacks 500.
    Scenario scenario = Scenario::make(2, 1000, Ratio{2, 1}, 0);
    scenario.capacity.resources[1].usable_capacity = 500;
    scenario.add_guarantee(ResourceId(1), ServiceClassId(1), 2000);
    scenario.stamp(0);
    const EvaluationResult result = evaluate_scenario(scenario, 0);
    CHECK_EQ(result.outcome, Outcome::EmergencyReduction);
    CHECK_EQ(amount_of(result, CorrectiveKind::IncreaseProtectedHeadroom, CorrectiveTarget::Domain), u64{1000});
    CHECK_EQ(amount_of(result, CorrectiveKind::RequestBorrowedCapacityRecall, CorrectiveTarget::Domain), u64{1000});
  }
  {
    // Only the minimum protected headroom is missing.
    Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 800);
    scenario.domain().min_protected_headroom_units = 300;
    scenario.stamp(0);
    const EvaluationResult result = evaluate_scenario(scenario, 0);
    CHECK_EQ(result.outcome, Outcome::PolicyRejected);
    CHECK_EQ(amount_of(result, CorrectiveKind::IncreaseProtectedHeadroom, CorrectiveTarget::Domain), u64{100});
  }
}

TEST(contract_engine_never_asks_to_reduce_more_than_is_committed) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{1, 1}, 1500);
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 100);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::EmergencyReduction);
  CHECK_EQ(amount_of(result, CorrectiveKind::ReduceContingentAdmissionBudget, CorrectiveTarget::Domain), u64{100});
}

TEST(contract_engine_every_class_above_its_share_is_corrected) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
  for (u64 id = 3; id <= 4; ++id) {
    ServiceClassRef cls = eligible_class(id);
    cls.has_contingent_share_cap = true;
    cls.contingent_share_cap_ppm = 100000;   // 200 of 2000 units
    scenario.policy.service_classes.push_back(cls);
  }
  scenario.add_demand(ResourceId(1), ServiceClassId(3), DemandKind::Contingent, 250);
  scenario.add_demand(ResourceId(1), ServiceClassId(4), DemandKind::Contingent, 270);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::ReductionRequired);
  CHECK_EQ(result.reason, ReasonCode::ServiceClassShareExceeded);
  CHECK_EQ(amount_for_class(result, CorrectiveKind::ReduceContingentAdmissionBudget, 3), u64{50});
  CHECK_EQ(amount_for_class(result, CorrectiveKind::ReduceContingentAdmissionBudget, 4), u64{70});

  std::reverse(scenario.admissions.records.begin(), scenario.admissions.records.end());
  scenario.refresh_digests();
  CHECK(evaluate_scenario(scenario, 0).result_digest == result.result_digest);
}

TEST(contract_engine_every_ineligible_class_is_named_with_its_own_amount) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
  ServiceClassRef second = eligible_class(3);
  second.oversubscription_eligible = false;
  scenario.policy.service_classes.push_back(second);
  scenario.add_demand(ResourceId(1), ServiceClassId(1), DemandKind::Contingent, 40);
  scenario.add_demand(ResourceId(1), ServiceClassId(3), DemandKind::Contingent, 5, 2);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::PolicyRejected);
  CHECK_EQ(amount_for_class(result, CorrectiveKind::FenceOversubscribedAdmission, 1), u64{40});
  CHECK_EQ(amount_for_class(result, CorrectiveKind::FenceOversubscribedAdmission, 3), u64{7});
}

TEST(contract_engine_the_order_of_contradictory_records_does_not_matter) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 0);
  scenario.add_demand(ResourceId(1), ServiceClassId(9), DemandKind::Contingent, 1);   // unknown class
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 1);
  scenario.admissions.records.back().pool = PoolId(5);                                // foreign pool
  scenario.stamp(0);
  Scenario reversed = scenario;
  std::reverse(reversed.admissions.records.begin(), reversed.admissions.records.end());
  reversed.refresh_digests();
  CHECK(scenario.admissions.provenance.payload_digest == reversed.admissions.provenance.payload_digest);
  const EvaluationResult first = evaluate_scenario(scenario, 0);
  const EvaluationResult second = evaluate_scenario(reversed, 0);
  CHECK_EQ(first.outcome, Outcome::ConflictingInput);
  CHECK_EQ(first.reason, second.reason);
  CHECK(first.result_digest == second.result_digest);
}

TEST(contract_engine_the_result_digest_covers_everything_the_result_states) {
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
  scenario.mirror_guarantees();
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 1950, 30);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  REQUIRE(!result.intents.empty());
  REQUIRE(!result.resources.empty());
  const auto differs = [&result](const EvaluationResult& changed) {
    return !(evaluation_result_digest(changed) == evaluation_result_digest(result));
  };
  EvaluationResult changed = result;
  changed.intents[0].service_class = ServiceClassId(77);
  CHECK(differs(changed));
  changed = result;
  changed.intents[0].resource = ResourceId(77);
  CHECK(differs(changed));
  changed = result;
  changed.accounting.approaching_limit = !changed.accounting.approaching_limit;
  CHECK(differs(changed));
  changed = result;
  changed.resources[0].usable_capacity += 1;
  CHECK(differs(changed));
  changed = result;
  changed.resources[0].contingent_pending += 1;
  CHECK(differs(changed));
  changed = result;
  changed.resources[0].binding_constraint = Constraint::UsableCapacity;
  CHECK(differs(changed));
  changed = result;
  changed.authority.capacity_generation = CapacitySnapshotGeneration(77);
  CHECK(differs(changed));
}

TEST(contract_engine_the_explanation_obeys_the_bounds_of_the_policy) {
  Scenario scenario = Scenario::make(4, 1000, Ratio{2, 1}, 100);
  scenario.policy.limits.max_explanation_lines = 6;
  scenario.policy.limits.max_explanation_bytes = 300;
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  ExplainOptions options;
  options.max_lines = 4000;
  options.max_bytes = 200000;
  const std::string text = explain_evaluation(scenario.policy, result, options);
  CHECK(text.size() <= 300);
  CHECK(std::count(text.begin(), text.end(), '\n') <= 6);
}

TEST(contract_engine_demand_without_any_capacity_exceeds_the_risk_budget) {
  Scenario scenario = Scenario::make(1, 0, Ratio{2, 1}, 0);
  scenario.add_demand(ResourceId(1), ServiceClassId(2), DemandKind::Contingent, 10);
  scenario.stamp(0);
  const EvaluationResult result = evaluate_scenario(scenario, 0);
  CHECK_EQ(result.outcome, Outcome::EmergencyReduction);
  CHECK_EQ(result.accounting.risk_budget_ceiling, u64{0});
  CHECK(result.accounting.risk_budget_exceeded);
}

TEST(contract_engine_a_decision_for_an_uncovered_domain_has_a_digest) {
  otest::GovernorFixture fixture("contract-uncovered");
  Scenario scenario = Scenario::make(1, 1000, Ratio{2, 1}, 100);
  scenario.stamp(0);
  REQUIRE(fixture.open(scenario.policy).ok());
  EvaluationRequest request;
  request.domain = OversubscriptionDomainId(42);
  Decision decision;
  REQUIRE(fixture.governor().evaluate(request, decision).ok());
  CHECK_EQ(decision.evaluation.outcome, Outcome::Unknown);
  CHECK_EQ(decision.evaluation.accounting.binding_constraint, Constraint::DomainNotCovered);
  CHECK(!decision.evaluation.result_digest.is_zero());
  CHECK(evaluation_result_digest(decision.evaluation) == decision.evaluation.result_digest);
}

TEST(contract_engine_random_populations_keep_every_invariant) {
  std::mt19937_64 random(20260143);
  for (int round = 0; round < 400; ++round) {
    Scenario scenario = random_scenario(random);
    REQUIRE(scenario.validate().ok());
    EvaluationResult last = evaluate_scenario(scenario, 0);
    for (int step = 0; step < 12; ++step) {
      if (last.new_oversubscription_authorized) {
        u64 room = 0;
        for (const auto& resource : last.resources) {
          CHECK_EQ(resource.overage, u64{0});
          room += resource.contingent_free;
        }
        const DomainAccounting& a = last.accounting;
        CHECK(last.authorized_increment_units > 0);
        CHECK(last.authorized_increment_units <= room);
        CHECK(a.committed_total + a.emergency_reserve + last.authorized_increment_units <= a.ceiling_total);
        CHECK(a.floor_required <= a.effective_usable_capacity);
      }
      if (last.outcome == Outcome::AtLimit) {
        CHECK(last.accounting.contingent_committed <= last.accounting.contingent_ceiling);
      }
      // One step: more demand, less capacity, or a member that degrades.
      Scenario next = scenario;
      const u64 action = pick(random, 0, 9);
      auto& capacity = next.capacity.resources[pick(random, 0, next.capacity.resources.size() - 1)];
      if (action < 7) {
        auto& record = next.admissions.records[pick(random, 0, next.admissions.records.size() - 1)];
        if (record.kind == DemandKind::Guaranteed) continue;
        record.committed_capacity += pick(random, 1, 250);
      } else if (action < 9) {
        capacity.usable_capacity -= std::min<u64>(capacity.usable_capacity, pick(random, 1, 100));
      } else if (capacity.health == ResourceHealth::Healthy) {
        capacity.health = ResourceHealth::Degraded;
        capacity.degraded_capacity_ppm = pick(random, 500000, 1000000);
      }
      next.stamp(0);
      const EvaluationResult now = evaluate_scenario(next, 0);
      if (action < 7) CHECK(outcome_severity(now.outcome) >= outcome_severity(last.outcome));
      CHECK(now.authorized_increment_units <= last.authorized_increment_units);
      CHECK(now.accounting.effective_ratio_ppm <= last.accounting.effective_ratio_ppm);
      scenario = std::move(next);
      last = now;
    }
    // Whoever does what the intent asks for returns to a legal state.
    for (int attempt = 0; attempt < 4 && last.outcome == Outcome::ReductionRequired; ++attempt) {
      apply_reductions(scenario, last);
      scenario.stamp(0);
      last = evaluate_scenario(scenario, 0);
    }
    CHECK(last.outcome != Outcome::ReductionRequired);
  }
}
