// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0
//
// memory-observatory CLI.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "memory_observatory/compare.h"
#include "memory_observatory/observatory.h"
#include "memory_observatory/provider.h"
#include "memory_observatory/report.h"
#include "memory_observatory/sampler.h"
#include "memory_observatory/trace.h"
#include "memory_observatory/version.h"

using namespace memory_observatory;

namespace {

void print_help() {
  std::printf(
    "memory-observatory -- open-source observability runtime for memory behavior\n"
    "\n"
    "usage: memory-observatory <command> [options]\n"
    "\n"
    "commands:\n"
    "  info                              print version and environment\n"
    "  providers                         list available providers and backends\n"
    "  domains                           list known memory domains\n"
    "  observe                           run one collection pass over providers\n"
    "  snapshot[--json]                  produce a system snapshot\n"
    "  watch [--count N] [--interval MS] bounded live watch\n"
    "  timeline [--domain ID]            query the retained timeline\n"
    "  diagnostics                       evaluate active diagnostics\n"
    "  explain <code>                    explain a diagnostic code\n"
    "  trace-record <file>               record a trace to <file> (binary)\n"
    "  trace-inspect <file>              inspect a trace file\n"
    "  trace-replay <file>               replay a trace into a fresh observatory\n"
    "  compare <before> <after>          compare two trace files\n"
    "  report [--json|--csv]             generate a session report\n"
    "  benchmark                         run a self-benchmark\n"
    "  --help                            show this help\n");
}

int cmd_info() {
  std::printf("memory-observatory %s\n", version::kString);
  std::printf("library version: %d.%d.%d\n", version::kMajor, version::kMinor, version::kPatch);
  return 0;
}

std::vector<Observation> run_observe(Observatory& obs, std::uint64_t seed,
                                     std::uint64_t count) {
  Sampler sampler(obs);
  auto prov = make_synthetic_provider("synthetic", seed, DomainKind::kHostRam);
  if (prov) {
    (void)sampler.add_provider(std::move(prov), "host");
    for (std::uint64_t i = 0; i < count; ++i) {
      (void)sampler.collect_once();
    }
  }
  std::vector<Observation> out;
  TimelineFilter tf;
  auto tl = obs.query_timeline(tf);
  if (tl.ok()) {
    for (const auto& e : tl.value().entries) out.push_back(e.observation);
  }
  return out;
}

struct Command {
  const char* name;
  int arguments;                      // how many it takes besides its options
  std::vector<std::string> numbers;   // options with a whole number
  std::vector<std::string> switches;
};

// Checks the command line of a known command. Returns false after a message for
// anything the command does not take: an option that is ignored misleads.
bool read_options(int argc, char** argv, std::map<std::string, std::uint64_t>& numbers) {
  static const Command commands[] = {
      {"info", 0, {}, {}}, {"providers", 0, {}, {}}, {"domains", 0, {}, {}}, {"observe", 0, {}, {}},
      {"snapshot", 0, {}, {"--json"}}, {"watch", 0, {"--count", "--interval"}, {}},
      {"timeline", 0, {"--domain"}, {}}, {"diagnostics", 0, {}, {}}, {"explain", 1, {}, {}},
      {"trace-record", 1, {}, {}}, {"trace-inspect", 1, {}, {}}, {"trace-replay", 1, {}, {}},
      {"compare", 2, {}, {"--json", "--csv"}}, {"report", 0, {}, {"--json", "--csv"}}, {"benchmark", 0, {}, {}}};
  const auto has = [](const std::vector<std::string>& list, const std::string& s) {
    return std::find(list.begin(), list.end(), s) != list.end();
  };
  for (const Command& c : commands) {
    if (std::string(argv[1]) != c.name) continue;
    int arguments = 0;
    for (int i = 2; i < argc; ++i) {
      const std::string a = argv[i];
      if (has(c.switches, a)) continue;
      if (has(c.numbers, a)) {
        const std::string text = i + 1 < argc ? argv[++i] : "";
        if (text.empty() || text.size() > 18 || text.find_first_not_of("0123456789") != std::string::npos) {
          std::fprintf(stderr, "%s needs a whole number\n", a.c_str());
          return false;
        }
        numbers[a] = std::strtoull(text.c_str(), nullptr, 10);
        continue;
      }
      if (a.rfind("--", 0) == 0 || ++arguments > c.arguments) {
        std::fprintf(stderr, "%s does not take '%s'\n", c.name, a.c_str());
        return false;
      }
    }
  }
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    print_help();
    return 2;
  }
  const std::string cmd = argv[1];
  if (cmd == "--help" || cmd == "-h" || cmd == "help") {
    print_help();
    return 0;
  }

  for (int i = 2; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0) { print_help(); return 0; }
  }
  std::map<std::string, std::uint64_t> options;
  if (!read_options(argc, argv, options)) return 2;

  if (cmd == "info") return cmd_info();

  if (cmd == "providers") {
    std::printf("available providers (Windows host):\n");
    bool found = false;
    auto host = make_host_memory_provider();
    if (host) { std::printf("  host            : available\n"); found = true; }
    auto proc = make_process_memory_provider();
    if (proc) { std::printf("  process         : available\n"); found = true; }
    auto commit = make_system_commit_provider();
    if (commit) { std::printf("  system-commit   : available\n"); found = true; }
    auto cuda = make_cuda_provider();
    if (cuda) { std::printf("  cuda            : loaded (query depends on runtime availability)\n"); found = true; }
    std::printf("  synthetic       : available\n");
    std::printf("  push            : available\n");
    if (!found) std::printf("  (no platform providers; synthetic/push remain available)\n");
    return 0;
  }

  if (cmd == "domains") {
    std::printf("known memory domains:\n");
    const DomainKind kinds[] = {DomainKind::kHostRam, DomainKind::kProcessCommit,
        DomainKind::kSystemCommit, DomainKind::kPinnedHost, DomainKind::kAcceleratorDevice,
        DomainKind::kSharedMemory, DomainKind::kFileBackedMapped, DomainKind::kPersistentStorage,
        DomainKind::kUserDefined};
    for (DomainKind k : kinds) std::printf("  %s\n", to_string(k));
    return 0;
  }

  if (cmd == "observe") {
    Observatory obs;
    auto obs_list = run_observe(obs, 42, 8);
    std::printf("collected %zu observations\n", obs_list.size());
    auto c = obs.counters();
    std::printf("retained=%llu ingested_total=%llu accounting_balanced=%s\n",
                (unsigned long long)c.retained, (unsigned long long)c.ingested_total,
                c.is_balanced() ? "yes" : "no");
    return 0;
  }

  if (cmd == "snapshot") {
    Observatory obs;
    auto ob = run_observe(obs, 7, 12);
    bool json = false;
    for (int i = 2; i < argc; ++i) if (std::strcmp(argv[i], "--json") == 0) json = true;
    auto snap = obs.snapshot();
    if (!snap.ok()) { std::fprintf(stderr, "snapshot failed: %s\n", snap.error().message().c_str()); return 1; }
    if (json) {
      std::printf("{\"snapshot\":{\"domains\":%zu,\"sources\":%zu,\"observations\":%llu}}\n",
                  snap.value().domains.size(), snap.value().sources.size(),
                  (unsigned long long)snap.value().observation_count);
    } else {
      std::printf("snapshot %llu: %zu domains, %zu sources, %llu observations\n",
                  (unsigned long long)snap.value().id.value(),
                  snap.value().domains.size(), snap.value().sources.size(),
                  (unsigned long long)snap.value().observation_count);
      std::printf("  active diagnostics: %zu\n", snap.value().active_diagnostics.size());
    }
    (void)ob;
    return 0;
  }

  if (cmd == "watch") {
    const std::uint64_t count = options.count("--count") ? options["--count"] : 5;
    const std::uint64_t interval_ms = std::min<std::uint64_t>(options.count("--interval") ? options["--interval"] : 100, 86400000);
    Observatory obs;
    Sampler sampler(obs);
    auto prov = make_synthetic_provider("watch", 1, DomainKind::kHostRam);
    if (!prov) { std::fprintf(stderr, "provider unavailable\n"); return 1; }
    (void)sampler.add_provider(std::move(prov), "host");
    for (std::uint64_t i = 0; i < count; ++i) {
      if (i != 0) std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
      (void)sampler.collect_once();
      auto c = obs.counters();
      std::printf("tick %llu: retained=%llu\n", (unsigned long long)(i + 1),
                  (unsigned long long)c.retained);
    }
    return 0;
  }

  if (cmd == "diagnostics") {
    Observatory obs;
    (void)run_observe(obs, 3, 40);
    auto diags = obs.evaluate_diagnostics();
    std::printf("%zu active diagnostics:\n", diags.size());
    for (const auto& d : diags) {
      std::printf("  [%s] %s: %s\n", to_string(d.kind), to_string(d.code), d.summary.c_str());
    }
    return 0;
  }

  if (cmd == "explain") {
    if (argc < 3) { std::fprintf(stderr, "usage: explain <code>\n"); return 2; }
    DiagnosticCode code = DiagnosticCode::kNone;
    const std::string s = argv[2];
    for (int i = 1; i <= static_cast<int>(DiagnosticCode::kDivergentSourceObservations); ++i) {
      if (s == to_string(static_cast<DiagnosticCode>(i))) code = static_cast<DiagnosticCode>(i);
    }
    if (code == DiagnosticCode::kNone) { std::fprintf(stderr, "unknown diagnostic code '%s'\n", s.c_str()); return 2; }
    Observatory obs;
    (void)run_observe(obs, 5, 40);
    auto ex = obs.explain(code);
    std::printf("code=%s kind=%s\n", to_string(code), to_string(ex.conclusion_kind));
    std::printf("narrative: %s\n", ex.narrative.c_str());
    for (const auto& lim : ex.limitations) std::printf("  limitation: %s\n", lim.c_str());
    return 0;
  }

  if (cmd == "timeline") {
    Observatory obs;
    (void)run_observe(obs, 9, 30);
    TimelineFilter tf;
    if (options.count("--domain")) tf.domain = DomainId{options["--domain"]};
    auto tl = obs.query_timeline(tf);
    if (!tl.ok()) { std::fprintf(stderr, "timeline query failed\n"); return 1; }
    std::printf("%zu timeline entries:\n", tl.value().size());
    for (const auto& e : tl.value().entries) {
      std::printf("  t=%lld src=%llu dom=%llu payload=%zu\n",
                  (long long)e.observation.timestamp.monotonic.nanoseconds(),
                  (unsigned long long)e.observation.source.value(),
                  (unsigned long long)e.observation.domain.value(),
                  e.observation.payload.index());
    }
    return 0;
  }

  if (cmd == "trace-record") {
    if (argc < 3) { std::fprintf(stderr, "usage: trace-record <file>\n"); return 2; }
    Observatory obs;
    (void)run_observe(obs, 11, 20);
    auto tr = obs.capture_trace();
    if (!tr.ok()) { std::fprintf(stderr, "capture failed\n"); return 1; }
    auto bin = serialize_trace_binary(tr.value());
    if (!bin.ok()) { std::fprintf(stderr, "serialize failed\n"); return 1; }
    std::ofstream f(argv[2], std::ios::binary);
    f.write(reinterpret_cast<const char*>(bin.value().data()), bin.value().size());
    f.close();
    if (!f) { std::fprintf(stderr, "cannot write %s\n", argv[2]); return 1; }
    std::printf("recorded %zu records to %s\n", tr.value().size(), argv[2]);
    return 0;
  }

  if (cmd == "trace-inspect") {
    if (argc < 3) { std::fprintf(stderr, "usage: trace-inspect <file>\n"); return 2; }
    std::ifstream f(argv[2], std::ios::binary);
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
    auto tr = deserialize_trace_binary(bytes.data(), bytes.size());
    if (!tr.ok()) { std::fprintf(stderr, "inspect failed: %s\n", tr.error().message().c_str()); return 1; }
    std::printf("trace %llu version=%u records=%zu format=%s\n",
                (unsigned long long)tr.value().id.value(),
                tr.value().version, tr.value().size(), tr.value().format.c_str());
    return 0;
  }

  if (cmd == "trace-replay") {
    if (argc < 3) { std::fprintf(stderr, "usage: trace-replay <file>\n"); return 2; }
    std::ifstream f(argv[2], std::ios::binary);
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
    auto tr = deserialize_trace_binary(bytes.data(), bytes.size());
    if (!tr.ok()) { std::fprintf(stderr, "replay failed: %s\n", tr.error().message().c_str()); return 1; }
    Observatory obs;
    ReplayResult rr = replay_trace(obs, tr.value(), {});
    std::printf("replayed %llu records, accepted=%llu rejected=%llu duplicates=%llu\n",
                (unsigned long long)rr.consumed, (unsigned long long)rr.accepted,
                (unsigned long long)rr.rejected, (unsigned long long)rr.duplicates);
    return 0;
  }

  if (cmd == "compare") {
    if (argc < 4) {
      std::fprintf(stderr, "usage: compare <left-trace> <right-trace> [--json|--csv]\n");
      return 2;
    }
    bool json = false, csv = false;
    for (int i = 4; i < argc; ++i) {
      if (std::strcmp(argv[i], "--json") == 0) json = true;
      if (std::strcmp(argv[i], "--csv") == 0) csv = true;
    }
    auto load_trace = [](const char* path, Trace& out) -> bool {
      std::ifstream f(path, std::ios::binary);
      if (!f) { std::fprintf(stderr, "cannot open %s\n", path); return false; }
      std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
      const bool jsonish = std::strlen(path) > 5 &&
                           std::strcmp(path + std::strlen(path) - 5, ".json") == 0;
      Result<Trace> tr;
      if (jsonish) {
        std::string text(bytes.begin(), bytes.end());
        tr = deserialize_trace_json(text);
      } else {
        tr = deserialize_trace_binary(bytes.data(), bytes.size());
        if (!tr.ok()) {
          std::string text(bytes.begin(), bytes.end());
          tr = deserialize_trace_json(text);
        }
      }
      if (!tr.ok()) {
        std::fprintf(stderr, "cannot parse trace %s: %s\n", path, tr.error().message().c_str());
        return false;
      }
      out = std::move(tr.value());
      return true;
    };
    Trace left, right;
    if (!load_trace(argv[2], left) || !load_trace(argv[3], right)) return 1;
    auto cmp = compare_traces(left, right);
    if (!cmp.ok()) { std::fprintf(stderr, "compare failed: %s\n", cmp.error().message().c_str()); return 1; }
    if (json) std::printf("%s\n", render_compare_json(cmp.value()).c_str());
    else if (csv) std::printf("%s", render_compare_csv(cmp.value()).c_str());
    else std::printf("%s", render_compare_text(cmp.value()).c_str());
    return 0;
  }

  if (cmd == "report") {
    Observatory obs;
    (void)run_observe(obs, 21, 30);
    auto rep = obs.make_report();
    if (!rep.ok()) { std::fprintf(stderr, "report failed\n"); return 1; }
    bool json = false, csv = false;
    for (int i = 2; i < argc; ++i) {
      if (std::strcmp(argv[i], "--json") == 0) json = true;
      if (std::strcmp(argv[i], "--csv") == 0) csv = true;
    }
    if (json) std::printf("%s\n", render_report_json(rep.value()).c_str());
    else if (csv) std::printf("%s", render_report_csv(rep.value()).c_str());
    else std::printf("%s", render_report_text(rep.value()).c_str());
    return 0;
  }

  if (cmd == "benchmark") {
    ObservatoryConfig cfg;
    cfg.history_capacity = 1000000;
    Observatory obs(cfg);
    SourceDescriptor sd; sd.name = "bench"; sd.kind = "synthetic";
    auto src = obs.register_source(sd);
    DomainSpec ds; ds.name = "host"; ds.kind = DomainKind::kHostRam;
    auto dom = obs.register_domain(ds);
    if (!src.ok() || !dom.ok()) return 1;
    const int n = 200000;
    auto t0 = MonotonicTimestamp::now();
    for (int i = 0; i < n; ++i) {
      Observation o;
      o.source = src.value();
      o.domain = dom.value();
      o.timestamp.monotonic = t0 + Duration{1000 * i};
      GaugeSample g; g.kind = MemoryKind::kAvailable; g.value = double(i);
      o.payload = g;
      (void)obs.observe(std::move(o));
    }
    auto t1 = MonotonicTimestamp::now();
    double secs = (t1 - t0).seconds();
    std::printf("ingest %d observations in %.3f s => %.0f obs/s\n", n, secs,
                secs > 0 ? n / secs : 0.0);
    return 0;
  }

  std::fprintf(stderr, "unknown command '%s'\n", cmd.c_str());
  print_help();
  return 2;
}
