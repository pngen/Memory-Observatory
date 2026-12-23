// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// Regression tests, one for each group of corrected defects.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <locale>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "framework.hpp"
#include "memory_observatory/compare.h"
#include "memory_observatory/observatory.h"
#include "memory_observatory/provider.h"
#include "memory_observatory/sampler.h"

using namespace memory_observatory;

namespace {

Observation at(std::int64_t ns, ObservationPayload payload, std::uint64_t source = 1) {
  Observation o;
  o.source = SourceId{source};
  o.domain = DomainId{1};
  o.timestamp.monotonic = MonotonicTimestamp{ns};
  o.payload = std::move(payload);
  return o;
}

ObservationPayload gauge(MemoryKind kind, double value) {
  GaugeSample g;
  g.kind = kind;
  g.value = value;
  return MetricSample{g};
}

bool reports(const Observatory& obs, DiagnosticCode code) {
  for (const auto& d : obs.evaluate_diagnostics()) if (d.code == code) return true;
  return false;
}

// One record with every field set, and one of each state.
Trace full_trace() {
  Trace t;
  t.id = TraceId{3};
  t.session = SessionId{4};
  Event e;
  e.type = EventType::kOther;
  e.message = "with \"quotes\"";
  e.annotations = {{"key", "value"}};
  Observation o = at(5, e);
  o.id = ObservationId{9};
  o.object = ObjectId{1}; o.process = ProcessId{2}; o.device = DeviceId{3}; o.worker = WorkerId{4};
  o.confidence = Confidence{0.123456789012345};
  o.freshness.age = Duration{77}; o.freshness.stale = true;
  Provenance& p = o.provenance;
  p.source = SourceId{1}; p.source_name = "name"; p.provider_version = "1.2"; p.machine_id = "machine";
  p.process = "process"; p.runtime_version = "r"; p.toolchain = "t"; p.os = "os"; p.architecture = "x64";
  p.accelerator = "gpu"; p.driver_version = "d"; p.capture_session = "s"; p.synthetic = true;
  p.wall_clock_trusted = true; p.confidence = Confidence{0.7}; p.freshness.stale = true;
  p.annotations = {{"a", "b"}};
  t.records.push_back({o});
  ObjectState object; object.object = ObjectId{21}; object.kind = MemoryKind::kLive; object.size = 10; object.resident = 5;
  ResidencyState residency; residency.resident = 1; residency.total = 2;
  TransferState transfer; transfer.moved = 3; transfer.duration = Duration{4};
  AllocationState allocation; allocation.allocated = 5; allocation.freed = 6; allocation.alloc_count = 7; allocation.free_count = 8;
  ReclaimState reclaim; reclaim.reclaimed = 9; reclaim.event_count = 10;
  CacheState cache; cache.resident = 11; cache.evicted = 12; cache.evict_count = 13;
  SystemState system; system.total_physical = 14; system.total_available = 15; system.total_committed = 16; system.total_paged_pool = 17;
  DistributionSample distribution; distribution.kind = MemoryKind::kLive;
  distribution.summary.min = 1e-9; distribution.summary.max = 1.0 / 3.0; distribution.summary.p50 = 0.1; distribution.summary.p90 = 0.2;
  for (const ObservationPayload& state : std::vector<ObservationPayload>{object, residency, transfer, allocation, reclaim, cache, system, MetricSample{distribution}}) {
    t.records.push_back({at(6, state)});
  }
  return t;
}

struct Grouping : std::numpunct<char> {
  char do_thousands_sep() const override { return '.'; }
  std::string do_grouping() const override { return "\3"; }
};

class Folder {
 public:
  Folder() : before_(std::filesystem::current_path()),
             path_(std::filesystem::temp_directory_path() /
                   ("memory_observatory_" + std::to_string(MonotonicTimestamp::now().nanoseconds()))) {
    std::filesystem::create_directories(path_);
    std::filesystem::current_path(path_);
  }
  ~Folder() {
    std::error_code ec;
    std::filesystem::current_path(before_, ec);
    std::filesystem::remove_all(path_, ec);
  }
 private:
  std::filesystem::path before_, path_;
};

int cli(const std::string& arguments) {
  const std::string command = "\"\"" + std::string(MEMORY_OBSERVATORY_TEST_CLI) + "\" " + arguments + " > out.txt 2> err.txt\"";
  return std::system(command.c_str());
}

std::string output() {
  std::ifstream f("out.txt", std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), {});
}

}  // namespace

TEST(regression_a_binary_trace_keeps_every_field) {
  const Trace t = full_trace();
  auto bytes = serialize_trace_binary(t);
  REQUIRE(bytes.ok());
  auto back = deserialize_trace_binary(bytes.value().data(), bytes.value().size());
  REQUIRE(back.ok());
  CHECK(back.value().records == t.records);
}

TEST(regression_a_json_trace_keeps_every_field) {
  const Trace t = full_trace();
  auto text = serialize_trace_json(t);
  REQUIRE(text.ok());
  auto back = deserialize_trace_json(text.value());
  REQUIRE(back.ok());
  CHECK(back.value().records == t.records);
}

TEST(regression_a_json_trace_ignores_the_locale) {
  Trace t;
  t.records.push_back({at(1234567890, gauge(MemoryKind::kLive, 1234567.25))});
  const std::locale before = std::locale::global(std::locale(std::locale::classic(), new Grouping));
  auto text = serialize_trace_json(t);
  std::locale::global(before);
  REQUIRE(text.ok());
  auto back = deserialize_trace_json(text.value());
  REQUIRE(back.ok());
  CHECK(back.value().records == t.records);
}

TEST(regression_what_no_reader_accepts_is_not_written) {
  Trace many, negative;
  many.records.push_back({at(1, gauge(MemoryKind::kLive, 1))});
  many.records[0].observation.annotations.resize(257);
  negative.records.push_back({at(-1, gauge(MemoryKind::kLive, 1))});
  CHECK(!serialize_trace_binary(many).ok());
  CHECK(!serialize_trace_json(many).ok());
  CHECK(!serialize_trace_binary(negative).ok());
  CHECK(!serialize_trace_json(negative).ok());
}

TEST(regression_a_replay_never_becomes_part_of_a_live_source) {
  ObservatoryConfig cfg;
  cfg.max_sources = 1;
  Observatory obs(cfg);
  REQUIRE(obs.observe(at(1, gauge(MemoryKind::kLive, 1), 1000)).accepted());
  Trace t;
  t.records.push_back({at(2, gauge(MemoryKind::kLive, 2))});
  const ReplayResult r = replay_trace(obs, t);
  CHECK_EQ(r.accepted, 0u);
  CHECK_EQ(r.rejected, 1u);
  CHECK_EQ(obs.retained_count(), 1u);
}

TEST(regression_a_replay_keeps_the_original_timing_when_asked) {
  Observatory obs;
  Trace t;
  t.records.push_back({at(1000000, gauge(MemoryKind::kLive, 1))});
  t.records.push_back({at(81000000, gauge(MemoryKind::kLive, 2))});
  ReplayOptions options;
  options.accelerated = false;
  const auto start = std::chrono::steady_clock::now();
  CHECK_EQ(replay_trace(obs, t, options).accepted, 2u);
  CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(75));
}

TEST(regression_a_sampler_may_be_stopped_by_several_threads) {
  for (int round = 0; round < 50; ++round) {
    Observatory obs;
    Sampler sampler(obs, {Duration{1000000}, false});
    REQUIRE(sampler.start().ok());
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back([&] { while (!go) {} (void)sampler.stop(); });
    go = true;
    for (auto& t : threads) t.join();
    CHECK(!sampler.running());
  }
}

namespace {
class Unruly final : public Provider {
 public:
  std::string name() const override {
    if (armed) throw std::runtime_error("name");
    return "unruly";
  }
  std::string kind() const override { return "test"; }
  std::string provider_version() const override { return "1"; }
  DomainKind primary_domain() const override { return DomainKind::kUserDefined; }
  bool available() const override { return true; }
  CollectResult collect() override {
    if (inside.exchange(true)) overlapped = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    inside = false;
    ++passes;
    return {};
  }
  std::atomic<bool> armed{false}, inside{false}, overlapped{false};
  std::atomic<int> passes{0};
};
}  // namespace

TEST(regression_a_provider_that_throws_does_not_end_the_worker) {
  Observatory obs;
  Sampler sampler(obs, {Duration{1000000}, false});
  auto provider = std::make_shared<Unruly>();
  REQUIRE(sampler.add_provider(provider).ok());
  provider->armed = true;
  REQUIRE(sampler.start().ok());
  while (provider->passes < 3) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  CHECK(sampler.stop().ok());
}

TEST(regression_collections_of_one_provider_do_not_overlap) {
  Observatory obs;
  Sampler sampler(obs);
  auto provider = std::make_shared<Unruly>();
  REQUIRE(sampler.add_provider(provider).ok());
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) threads.emplace_back([&] { for (int k = 0; k < 5; ++k) (void)sampler.collect_once(); });
  for (auto& t : threads) t.join();
  CHECK(!provider->overlapped);
  CHECK_EQ(provider->passes.load(), 20);
}

TEST(regression_a_refused_provider_leaves_no_live_source) {
  ObservatoryConfig cfg;
  cfg.max_domains = 0;
  Observatory obs(cfg);
  Sampler sampler(obs);
  CHECK(!sampler.add_provider(std::make_shared<Unruly>()).ok());
  CHECK(!reports(obs, DiagnosticCode::kMissingProvider));
}

TEST(regression_the_seed_selects_the_synthetic_series) {
  auto a = make_synthetic_provider("a", 1, DomainKind::kHostRam);
  auto b = make_synthetic_provider("b", 2, DomainKind::kHostRam);
  auto c = make_synthetic_provider("c", 2, DomainKind::kHostRam);
  const double of_b = *b->collect().samples[0].gauge_value;
  CHECK(*a->collect().samples[0].gauge_value != of_b);
  CHECK_EQ(*c->collect().samples[0].gauge_value, of_b);
}

TEST(regression_a_recent_trend_is_not_hidden_by_old_samples) {
  Observatory obs;
  std::int64_t t = 0;
  for (int i = 0; i < 100; ++i) (void)obs.observe(at(++t, gauge(MemoryKind::kAllocated, i % 2 ? 1000 : 1010)));
  for (int i = 0; i < 20; ++i) (void)obs.observe(at(++t, gauge(MemoryKind::kAllocated, 1000 + 40 * i)));
  CHECK(reports(obs, DiagnosticCode::kSustainedCapacityGrowth));
}

TEST(regression_old_oscillation_is_over) {
  Observatory obs;
  const std::int64_t second = 1000000000;
  for (int i = 0; i < 20; ++i) (void)obs.observe(at(i * second, gauge(MemoryKind::kAllocated, i % 2 ? 1000 : 2000)));
  CHECK(reports(obs, DiagnosticCode::kOscillationFlapping));
  for (int i = 0; i < 20; ++i) (void)obs.observe(at((1000 + i) * second, gauge(MemoryKind::kAllocated, 1500)));
  CHECK(!reports(obs, DiagnosticCode::kOscillationFlapping));
}

TEST(regression_allocation_churn_is_reported) {
  Observatory churning, growing;
  for (int i = 1; i <= 8; ++i) {
    AllocationState s;
    s.allocated = 1000; s.freed = 900;
    (void)churning.observe(at(i, s));
    s.freed = 100;
    (void)growing.observe(at(i, s));
  }
  CHECK(reports(churning, DiagnosticCode::kAllocationChurn));
  CHECK(!reports(growing, DiagnosticCode::kAllocationChurn));
}

TEST(regression_a_window_has_a_delta_and_a_rate) {
  Observatory obs;
  const std::int64_t second = 1000000000;
  const std::uint64_t values[] = {100, 300, 50};   // the counter starts again before the last one
  for (int i = 0; i < 3; ++i) {
    CounterSample c;
    c.kind = MemoryKind::kAllocated;
    c.value = values[i];
    (void)obs.observe(at((i + 1) * second, MetricSample{c}));
  }
  auto r = obs.aggregate_timeline({}, [](const Observation& o) -> std::optional<double> {
    return static_cast<double>(*std::get<CounterSample>(std::get<MetricSample>(o.payload)).value);
  }, Window{MonotonicTimestamp{0}, Duration{10 * second}});
  REQUIRE(r.ok());
  REQUIRE(r.value().delta && r.value().delta->value && r.value().rate && r.value().rate->per_second);
  CHECK_EQ(*r.value().delta->value, 250.0);
  CHECK(r.value().delta->reset);
  CHECK_EQ(*r.value().rate->per_second, 125.0);
}

TEST(regression_a_snapshot_names_the_domain_of_a_state) {
  Observatory obs;
  DomainState ds;
  ds.capacity.physical = 100;
  (void)obs.observe(at(1, ds));
  auto snap = obs.snapshot();
  REQUIRE(snap.ok());
  REQUIRE(snap.value().domains.size() == 1);
  CHECK_EQ(snap.value().domains[0].domain, DomainId{1});
}

TEST(regression_a_failing_provider_is_not_healthy) {
  Observatory obs;
  Sampler sampler(obs);
  auto provider = std::make_shared<Unruly>();   // every collection of it fails
  auto ids = sampler.add_provider(provider);
  REQUIRE(ids.ok());
  for (int i = 0; i < 3; ++i) (void)sampler.collect_once();
  CHECK(obs.source_info(ids.value().first).value().health == SourceHealth::kFailed);
  CHECK(reports(obs, DiagnosticCode::kMissingProvider));
  CHECK_EQ(obs.snapshot().value().stale_sources, 1u);
  Event e;
  e.type = EventType::kProviderRecovered;
  (void)obs.observe(at(MonotonicTimestamp::now().nanoseconds(), e, ids.value().first.value()));
  CHECK(obs.source_info(ids.value().first).value().health == SourceHealth::kHealthy);
  CHECK(!reports(obs, DiagnosticCode::kMissingProvider));
  e.type = EventType::kProviderUnavailable;   // from before the recovery, arriving late
  (void)obs.observe(at(1, e, ids.value().first.value()));
  CHECK(obs.source_info(ids.value().first).value().health == SourceHealth::kHealthy);
}

TEST(regression_a_provider_event_names_its_provider) {
  Observatory obs;
  Sampler sampler(obs);
  auto ids = sampler.add_provider(std::make_shared<Unruly>());
  REQUIRE(ids.ok());
  (void)sampler.collect_once();
  auto tl = obs.query_timeline({});
  REQUIRE(tl.ok() && tl.value().size() == 1);
  const Provenance& p = tl.value().entries[0].observation.provenance;
  CHECK_EQ(p.source, ids.value().first);
  CHECK_EQ(p.source_name, std::string("unruly"));
  CHECK_EQ(p.provider_version, std::string("1"));
}

TEST(regression_a_sample_keeps_the_kind_of_its_domain) {
  Observatory obs;
  Sampler sampler(obs);
  std::shared_ptr<Provider> push = make_push_provider("push");
  REQUIRE(sampler.add_provider(push).ok());
  Provider::Sample sample;
  sample.domain_kind = DomainKind::kPinnedHost;
  sample.kind = MemoryKind::kLive;
  sample.gauge_value = 1.0;
  REQUIRE(push_sample(*push, sample));
  (void)sampler.collect_once();
  auto tl = obs.query_timeline({});
  REQUIRE(tl.ok() && tl.value().size() == 1);
  CHECK(tl.value().entries[0].observation.domain_kind == DomainKind::kPinnedHost);
}

TEST(regression_synthetic_data_is_not_called_live) {
  Observatory obs;
  Sampler sampler(obs);
  REQUIRE(sampler.add_provider(make_synthetic_provider("s", 1, DomainKind::kHostRam)).ok());
  (void)sampler.collect_once();
  auto snap = obs.snapshot();
  auto report = obs.make_report();
  auto trace = obs.capture_trace();
  REQUIRE(snap.ok() && report.ok() && trace.ok());
  REQUIRE(snap.value().provenance_summary.size() == 1 && report.value().provenance.size() == 1);
  for (const Provenance& p : {snap.value().provenance_summary[0], report.value().provenance[0],
                              trace.value().records[0].observation.provenance}) {
    CHECK(p.mechanism == ObservationMechanism::kSynthetic);
    CHECK(p.synthetic);
    CHECK_EQ(p.provider_version, std::string("1.0.0"));
  }
  CHECK_EQ(trace.value().capture_mechanism, std::string("synthetic"));
  (void)obs.observe(at(1, gauge(MemoryKind::kLive, 1), 77));
  CHECK_EQ(obs.capture_trace().value().capture_mechanism, std::string("mixed"));
}

TEST(regression_a_summary_keeps_what_a_source_was_registered_with) {
  Observatory obs;
  SourceDescriptor sd;
  sd.name = "agent"; sd.kind = "push"; sd.provider_version = "2.1"; sd.machine_id = "m";
  REQUIRE(obs.register_source(sd).ok());
  auto snap = obs.snapshot();
  REQUIRE(snap.ok() && snap.value().provenance_summary.size() == 1);
  CHECK_EQ(snap.value().provenance_summary[0].provider_version, std::string("2.1"));
  CHECK(snap.value().provenance_summary[0].machine_id == std::optional<std::string>("m"));
}

TEST(regression_a_snapshot_summarizes_what_it_covers) {
  ObservatoryConfig cfg;
  cfg.diagnostics.stale_after = Duration{1000000};
  Observatory obs(cfg);
  CHECK(!obs.snapshot().value().confidence_summary.valid());   // nothing is known yet
  for (const double score : {0.2, 0.4}) {
    Observation o = at(1, gauge(MemoryKind::kLive, 1));
    o.provenance.confidence = Confidence{score};
    (void)obs.observe(std::move(o));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  auto snap = obs.snapshot();
  REQUIRE(snap.ok());
  CHECK(std::fabs(snap.value().confidence_summary.score() - 0.3) < 1e-9);
  REQUIRE(snap.value().freshness_summary.age.has_value());
  CHECK(*snap.value().freshness_summary.age >= Duration{10000000});
  CHECK(snap.value().freshness_summary.stale);
}

TEST(regression_two_series_that_never_move_are_not_correlated) {
  Observatory obs;
  for (int i = 0; i < 29; ++i) {
    (void)obs.observe(at(i, gauge(MemoryKind::kAllocated, 48204713349.0)));
    (void)obs.observe(at(i, gauge(MemoryKind::kAvailable, 31750128627.0)));
  }
  CHECK(obs.evaluate_correlations().empty());
}

TEST(regression_a_correlation_names_its_observations) {
  Observatory obs;
  for (int i = 0; i < 5; ++i) {
    (void)obs.observe(at(i, gauge(MemoryKind::kAllocated, 100 + i)));
    (void)obs.observe(at(i, gauge(MemoryKind::kAvailable, 100 - i)));
  }
  const auto found = obs.evaluate_correlations();
  REQUIRE(found.size() == 1);
  CHECK_EQ(found[0].observations.size(), std::size_t{10});
}

TEST(regression_pressure_that_rose_and_stayed_is_persistent) {
  Observatory obs;
  PressureState p;
  p.level = 0.1;
  (void)obs.observe(at(1, p));
  p.level = 0.95;
  for (int i = 0; i < 6; ++i) (void)obs.observe(at(2 + i, p));
  CHECK(reports(obs, DiagnosticCode::kPersistentPressure));
  CHECK(!reports(obs, DiagnosticCode::kRecoveryAfterPressure));
  p.level = 0.1;
  (void)obs.observe(at(10, p));
  CHECK(!reports(obs, DiagnosticCode::kPersistentPressure));
  CHECK(reports(obs, DiagnosticCode::kRecoveryAfterPressure));
}

TEST(regression_a_pressure_level_that_is_no_number_is_unknown) {
  Observatory obs;
  PressureState p;
  p.level = std::nan("");
  for (int i = 0; i < 6; ++i) (void)obs.observe(at(1 + i, p));
  CHECK(!reports(obs, DiagnosticCode::kPersistentPressure));
}

TEST(regression_a_diagnostic_shows_its_evidence) {
  Observatory obs;
  DomainState ds;
  ds.capacity.physical = 100; ds.capacity.governed = 200;
  (void)obs.observe(at(1, ds));
  PressureState p;
  for (const double level : {0.9, 0.1, 0.9, 0.9, 0.9, 0.9, 0.9}) {
    p.level = level;
    (void)obs.observe(at(2, p));
  }
  (void)obs.observe(at(3, gauge(MemoryKind::kCommitted, 100), 1));
  (void)obs.observe(at(3, gauge(MemoryKind::kCommitted, 900), 2));
  REQUIRE(obs.advance_generation(SourceId{1}).ok());
  int seen = 0;
  for (const auto& d : obs.evaluate_diagnostics()) {
    if (d.code != DiagnosticCode::kImpossibleAccounting && d.code != DiagnosticCode::kPersistentPressure &&
        d.code != DiagnosticCode::kRecoveryAfterPressure && d.code != DiagnosticCode::kSourceReset &&
        d.code != DiagnosticCode::kDivergentSourceObservations) continue;
    ++seen;
    CHECK(!d.evidence.empty());
  }
  CHECK_EQ(seen, 5);
}

TEST(regression_a_caller_cannot_loosen_the_trace_limits) {
  Trace t;
  t.records.push_back({at(1, gauge(MemoryKind::kLive, 1))});
  auto text = serialize_trace_json(t);
  REQUIRE(text.ok());
  std::string many = "\"annotations\":[{}";
  for (int i = 0; i < 299; ++i) many += ",{}";
  const std::string none = "\"annotations\":[]";
  const std::size_t place = text.value().find(none);
  REQUIRE(place != std::string::npos);
  TraceLimits loose;
  loose.max_annotation_count = 1000;
  CHECK(!deserialize_trace_json(std::string(text.value()).replace(place, none.size(), many + "]"), loose).ok());
  // The same in the binary form, where a record count is what is asked for.
  loose.max_records = static_cast<std::size_t>(-1);
  auto bytes = serialize_trace_binary(t);
  REQUIRE(bytes.ok());
  std::vector<std::uint8_t> huge = bytes.value();
  huge[16] = 0x81; huge[17] = 0x96; huge[18] = 0x98;   // 10000001 records
  std::uint32_t crc = 0xffffffffu;
  for (std::size_t i = 0; i + 4 < huge.size(); ++i) {
    crc ^= huge[i];
    for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  crc ^= 0xffffffffu;
  for (std::size_t i = 0; i < 4; ++i) huge[huge.size() - 4 + i] = static_cast<std::uint8_t>((crc >> (8 * i)) & 0xffu);
  auto read = deserialize_trace_binary(huge.data(), huge.size(), loose);
  REQUIRE(!read.ok());
  CHECK(read.error().code() == ErrorCode::kBoundExceeded);
}

TEST(regression_a_comparison_counts_every_record) {
  Observatory obs;
  (void)obs.observe(at(1, gauge(MemoryKind::kLive, 1)));   // is given the id 1
  Observation supplied = at(2, gauge(MemoryKind::kLive, 2));
  supplied.id = ObservationId{1};
  REQUIRE(obs.observe(std::move(supplied)).accepted());
  const Trace t = obs.capture_trace().value();
  auto cmp = compare_traces(t, t);
  REQUIRE(cmp.ok());
  CHECK_EQ(cmp.value().left_observations, 2u);
}

TEST(regression_reports_ignore_the_locale) {
  Observatory obs;
  for (int i = 0; i < 1200; ++i) (void)obs.observe(at(i, gauge(MemoryKind::kLive, 1234567.0)));
  const Report report = obs.make_report().value();
  const ComparisonReport cmp = compare_traces(obs.capture_trace().value(), Trace{}).value();
  const std::string expected[] = {render_report_json(report), render_report_csv(report),
                                  render_compare_json(cmp), render_compare_csv(cmp)};
  const std::locale before = std::locale::global(std::locale(std::locale::classic(), new Grouping));
  const std::string actual[] = {render_report_json(report), render_report_csv(report),
                                render_compare_json(cmp), render_compare_csv(cmp)};
  std::locale::global(before);
  for (int i = 0; i < 4; ++i) CHECK_EQ(actual[i], expected[i]);
}

TEST(regression_a_subscriber_removed_by_another_is_not_called) {
  Observatory obs;
  int calls = 0;
  SubscriptionId a, b;
  a = obs.subscribe([&](const Observation&) { ++calls; (void)obs.unsubscribe(b); });
  b = obs.subscribe([&](const Observation&) { ++calls; (void)obs.unsubscribe(a); });
  REQUIRE(obs.observe(at(1, gauge(MemoryKind::kLive, 1))).accepted());
  CHECK_EQ(calls, 1);
}

TEST(regression_a_replay_keeps_the_recorded_sources_apart) {
  ObservatoryConfig cfg;
  cfg.reject_stale = true;
  Observatory live(cfg), fresh(cfg);
  for (int i = 1; i <= 4; ++i) {
    const bool first = i % 2 != 0;
    Observation o = at(i, gauge(MemoryKind::kCommitted, first ? 1000.0 : 2000.0), first ? 1u : 2u);
    o.generation = Generation{first ? 2u : 1u};
    REQUIRE(live.observe(o).accepted());
  }
  auto trace = live.capture_trace();
  REQUIRE(trace.ok());
  CHECK_EQ(replay_trace(fresh, trace.value()).accepted, 4u);
  CHECK(!reports(live, DiagnosticCode::kSourceReset));
  CHECK(!reports(fresh, DiagnosticCode::kSourceReset));
  CHECK(reports(live, DiagnosticCode::kDivergentSourceObservations));
  CHECK(reports(fresh, DiagnosticCode::kDivergentSourceObservations));
}

namespace {
// Counts its collections, and gives nothing while it is down.
class Rising final : public Provider {
 public:
  std::string name() const override { return "rising"; }
  std::string kind() const override { return "test"; }
  std::string provider_version() const override { return "1"; }
  DomainKind primary_domain() const override { return DomainKind::kUserDefined; }
  bool available() const override { return !down; }
  CollectResult collect() override {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CollectResult r;
    r.ok = true;
    Sample s;
    s.kind = MemoryKind::kAllocated;
    s.counter_value = ++count;
    r.samples.push_back(s);
    return r;
  }
  bool down = false;
  std::uint64_t count = 0;
};
}  // namespace

TEST(regression_samples_keep_the_order_in_which_they_were_taken) {
  Observatory obs;
  Sampler sampler(obs);
  REQUIRE(sampler.add_provider(std::make_shared<Rising>()).ok());
  auto second = sampler.add_provider(std::make_shared<Rising>());
  REQUIRE(second.ok());
  // A second pass overtakes the first one between its two providers.
  bool overtaken = false;
  (void)obs.subscribe([&](const Observation&) {
    if (overtaken) return;
    overtaken = true;
    (void)sampler.collect_once();
  });
  (void)sampler.collect_once();
  TimelineFilter of_second;
  of_second.source = second.value().first;
  auto tl = obs.query_timeline(of_second);
  REQUIRE(tl.ok());
  REQUIRE(tl.value().size() == 2);
  for (std::size_t i = 0; i < 2; ++i) {
    const Observation& o = tl.value().entries[i].observation;
    CHECK_EQ(*std::get<CounterSample>(std::get<MetricSample>(o.payload)).value, static_cast<std::uint64_t>(i + 1));
  }
}

TEST(regression_a_newer_generation_marks_when_it_came) {
  Observatory obs;
  (void)obs.observe(at(1, gauge(MemoryKind::kLive, 1)));
  Observation newer = at(2, gauge(MemoryKind::kLive, 1));
  newer.generation = Generation{2};
  const MonotonicTimestamp before = MonotonicTimestamp::now();
  (void)obs.observe(std::move(newer));
  CHECK(obs.source_info(SourceId{1}).value().last_generation_change >= before);
}

#if defined(_WIN32)
TEST(regression_committed_memory_is_no_counter) {
  for (auto make : {make_process_memory_provider, make_system_commit_provider}) {
    auto provider = make();
    REQUIRE(provider != nullptr);
    const Provider::CollectResult r = provider->collect();
    REQUIRE(r.ok);
    // What it falls by would be read as a reset, and all of it as growth.
    for (const auto& s : r.samples) CHECK(s.gauge_value && !s.counter_value);
  }
}

TEST(regression_the_command_line_does_what_it_says) {
  Folder folder;
  CHECK(cli("trace-record no/such/folder/t.bin") != 0);
  CHECK_EQ(cli("trace-record t.bin"), 0);
  CHECK_EQ(cli("trace-replay t.bin"), 0);
  CHECK_EQ(cli("watch --count 12abc"), 2);
  CHECK_EQ(cli("watch --cuont 3"), 2);
  const auto start = std::chrono::steady_clock::now();
  CHECK_EQ(cli("watch --count 3 --interval 150"), 0);
  CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(290));
  CHECK_EQ(cli("timeline --domain 999"), 0);
  CHECK(output().rfind("0 timeline entries", 0) == 0);
  CHECK_EQ(cli("explain allocation_churn"), 0);
  CHECK_EQ(cli("report --help"), 0);
  CHECK(output().rfind("memory-observatory --", 0) == 0);
}
#endif
