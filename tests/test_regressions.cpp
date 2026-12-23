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
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "framework.hpp"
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
  ObjectState object; object.kind = MemoryKind::kLive; object.size = 10; object.resident = 5;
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

#if defined(_WIN32)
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
