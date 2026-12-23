// Copyright 2026 Summon Software Labs
// SPDX-License-Identifier: Apache-2.0

#include "memory_observatory/trace.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <locale>
#include <map>
#include <sstream>
#include <string_view>

namespace memory_observatory {

namespace {

constexpr std::size_t kHeaderSize = 24;

// Header flag: every record is followed by the rest of its provenance, its own
// confidence and freshness and the annotations of its event. Traces written
// before the flag existed have a zero here.
constexpr std::uint32_t kFlagFullRecords = 1;
// Header flag, only set together with the one above: an object state is
// followed by the id of its object.
constexpr std::uint32_t kFlagObjectIds = 2;

// The limits a reader applies: a caller may tighten them but never loosen them.
TraceLimits tightened(const TraceLimits& asked) {
  TraceLimits limits;
  limits.max_records = std::min(limits.max_records, asked.max_records);
  limits.max_annotation_count = std::min(limits.max_annotation_count, asked.max_annotation_count);
  limits.max_annotation_bytes = std::min(limits.max_annotation_bytes, asked.max_annotation_bytes);
  limits.max_string_bytes = std::min(limits.max_string_bytes, asked.max_string_bytes);
  limits.max_payload_bytes = std::min(limits.max_payload_bytes, asked.max_payload_bytes);
  return limits;
}

// Whether a decoded integer is one of an enum's values. Every enum a trace
// carries counts up from zero, so its last enumerator bounds the range.
template <typename E>
bool enum_in_range(std::int64_t v, E last) {
  return v >= 0 && v <= static_cast<std::int64_t>(last);
}

bool memory_kind_ok(std::int64_t v) { return enum_in_range(v, MemoryKind::kOther); }

class BinaryWriter {
 public:
  void u8(std::uint8_t v) { dbuf_.push_back(v); }
  void u32(std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      dbuf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xffu));
    }
  }
  void u64(std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
      dbuf_.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xffu));
    }
  }
  void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
  void f64(double v) {
    std::uint64_t bits = 0;
    static_assert(sizeof(v) == sizeof(bits), "double size mismatch");
    std::memcpy(&bits, &v, sizeof(bits));
    u64(bits);
  }
  void blob(std::string_view s) {
    u32(static_cast<std::uint32_t>(s.size()));
    dbuf_.insert(dbuf_.end(), s.begin(), s.end());
  }
  void ostr(const std::string& s) {
    u8(s.empty() ? 0 : 1);
    if (!s.empty()) blob(s);
  }
  void odou(std::optional<double> v) {
    u8(v && std::isfinite(*v) ? 1 : 0);
    f64(v ? *v : 0.0);
  }
  void ou64(std::optional<Bytes> v) {
    u8(v ? 1 : 0);
    u64(v ? *v : 0);
  }
  [[nodiscard]] const std::vector<std::uint8_t>& data() const { return dbuf_; }

 private:
  std::vector<std::uint8_t> dbuf_;
};

class BinaryReader {
 public:
  BinaryReader(const std::uint8_t* d, std::size_t n) : data_(d), size_(n) {}
  bool u8(std::uint8_t& v) { if (!need(1)) return false; v = data_[pos_++]; return true; }
  bool u32(std::uint32_t& v) {
    if (!need(4)) return false;
    v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(data_[pos_++]) << (8 * i);
    return true;
  }
  bool u64(std::uint64_t& v) {
    if (!need(8)) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(data_[pos_++]) << (8 * i);
    return true;
  }
  bool i64(std::int64_t& v) { std::uint64_t u; if (!u64(u)) return false; v = static_cast<std::int64_t>(u); return true; }
  bool f64(double& v) { std::uint64_t bits; if (!u64(bits)) return false; std::memcpy(&v, &bits, sizeof(v)); return true; }
  bool blob(std::string& out, std::size_t maxb) {
    std::uint32_t len = 0;
    if (!u32(len)) return false;
    if (len > maxb) return false;
    if (!need(len)) return false;
    out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
    pos_ += len;
    return true;
  }
  bool ostr(std::string& out, bool& present, std::size_t maxb) {
    std::uint8_t p = 0;
    if (!u8(p)) return false;
    present = (p != 0);
    if (present) return blob(out, maxb);
    return true;
  }
  bool odou(std::optional<double>& out) {
    std::uint8_t p = 0; double v = 0;
    if (!u8(p) || !f64(v)) return false;
    if (p) {
      if (!std::isfinite(v)) return false;  // a value that is present is finite
      out = v;
    }
    return true;
  }
  bool ou64(std::optional<Bytes>& out) {
    std::uint8_t p = 0; std::uint64_t v = 0;
    if (!u8(p) || !u64(v)) return false;
    if (p) out = v;
    return true;
  }
  [[nodiscard]] std::size_t remaining() const { return size_ > pos_ ? size_ - pos_ : 0; }
  [[nodiscard]] bool empty() const { return pos_ >= size_; }
 private:
  bool need(std::size_t n) const { return n <= size_ && pos_ <= size_ - n; }
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_ = 0;
};

std::uint32_t crc32(const std::uint8_t* data, std::size_t n) {
  std::uint32_t crc = 0xffffffffu;
  for (std::size_t i = 0; i < n; ++i) {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xffffffffu;
}

// What a reader refuses under the default limits is not written in the first
// place: such a recording would be lost, and nobody would know until it is read.
Error check_writable(const Trace& trace) {
  const TraceLimits limits;
  const auto text = [&](const std::string& s) { return s.size() <= limits.max_string_bytes; };
  const auto notes = [&](const auto& list) {
    if (list.size() > limits.max_annotation_count) return false;
    for (const auto& [key, value] : list) {
      if (key.size() > limits.max_annotation_bytes || value.size() > limits.max_annotation_bytes) return false;
    }
    return true;
  };
  if (trace.records.size() > limits.max_records || !notes(trace.annotations) || !text(trace.format) ||
      !text(trace.capture_machine) || !text(trace.capture_toolchain) || !text(trace.capture_os) ||
      !text(trace.capture_arch) || !text(trace.capture_mechanism)) {
    return make_error(ErrorCode::kBoundExceeded, "trace exceeds the limits a reader applies");
  }
  for (const auto& rec : trace.records) {
    const Observation& o = rec.observation;
    const Provenance& p = o.provenance;
    const auto* e = std::get_if<Event>(&o.payload);
    const auto* t = std::get_if<TransferState>(&o.payload);
    if (o.timestamp.monotonic.nanoseconds() < 0 || (t && t->duration && t->duration->negative())) {
      return make_error(ErrorCode::kInvalidTimestamp, "negative time in a trace record");
    }
    if (!notes(o.annotations) || !notes(p.annotations) || !text(p.source_name) || !text(p.provider_version) ||
        !text(p.process) || !text(p.runtime_version) || !text(p.toolchain) || !text(p.os) || !text(p.architecture) ||
        !text(p.driver_version) || !text(p.capture_session) || (p.machine_id && !text(*p.machine_id)) ||
        (p.accelerator && !text(*p.accelerator)) || (e && (!notes(e->annotations) || (e->message && !text(*e->message))))) {
      return make_error(ErrorCode::kBoundExceeded, "trace record exceeds the limits a reader applies");
    }
  }
  return Error{};
}

template <typename List>
void write_pairs(BinaryWriter& w, const List& list) {
  w.u32(static_cast<std::uint32_t>(list.size()));
  for (const auto& [key, value] : list) { w.blob(key); w.blob(value); }
}

template <typename List>
bool read_pairs(BinaryReader& r, List& list, const TraceLimits& limits) {
  std::uint32_t n = 0;
  if (!r.u32(n) || n > limits.max_annotation_count) return false;
  for (std::uint32_t i = 0; i < n; ++i) {
    std::string key, value;
    if (!r.blob(key, limits.max_annotation_bytes) || !r.blob(value, limits.max_annotation_bytes)) return false;
    list.push_back({std::move(key), std::move(value)});
  }
  return true;
}

void write_freshness(BinaryWriter& w, const Freshness& f) {
  w.u8(f.age ? 1 : 0); w.i64(f.age ? f.age->nanoseconds() : 0); w.u8(f.stale ? 1 : 0);
}

bool read_freshness(BinaryReader& r, Freshness& f) {
  std::uint8_t has_age = 0, stale = 0;
  std::int64_t age = 0;
  if (!r.u8(has_age) || !r.i64(age) || !r.u8(stale)) return false;
  if (has_age) f.age = Duration{age};
  f.stale = stale != 0;
  return true;
}

void write_rest(BinaryWriter& w, const Observation& o) {
  const Provenance& p = o.provenance;
  w.odou(o.confidence.valid() ? std::optional<double>{o.confidence.score()} : std::nullopt);
  write_freshness(w, o.freshness);
  write_freshness(w, p.freshness);
  w.u64(p.source.value());
  for (const std::string* s : {&p.provider_version, &p.process, &p.runtime_version, &p.toolchain, &p.os,
                               &p.architecture, &p.driver_version, &p.capture_session}) w.blob(*s);
  w.u8(p.accelerator ? 1 : 0);
  w.blob(p.accelerator ? *p.accelerator : std::string());
  w.u8(p.synthetic ? 1 : 0);
  write_pairs(w, p.annotations);
  const auto* e = std::get_if<Event>(&o.payload);
  write_pairs(w, e ? e->annotations : std::vector<Annotation>{});
  if (const auto* s = std::get_if<ObjectState>(&o.payload)) w.u64(s->object.value());
}

bool read_rest(BinaryReader& r, Observation& o, const TraceLimits& limits, bool object_ids) {
  Provenance& p = o.provenance;
  std::optional<double> confidence;
  std::uint64_t source = 0;
  if (!r.odou(confidence) || (confidence && !(*confidence >= 0.0 && *confidence <= 1.0)) ||
      !read_freshness(r, o.freshness) || !read_freshness(r, p.freshness) || !r.u64(source)) return false;
  if (confidence) o.confidence = Confidence{*confidence};
  p.source = SourceId{source};
  for (std::string* s : {&p.provider_version, &p.process, &p.runtime_version, &p.toolchain, &p.os,
                         &p.architecture, &p.driver_version, &p.capture_session}) {
    if (!r.blob(*s, limits.max_string_bytes)) return false;
  }
  std::uint8_t has_accelerator = 0, synthetic = 0;
  std::string accelerator;
  if (!r.u8(has_accelerator) || !r.blob(accelerator, limits.max_string_bytes) || !r.u8(synthetic)) return false;
  if (has_accelerator) p.accelerator = std::move(accelerator);
  p.synthetic = synthetic != 0;
  std::vector<Annotation> of_event;
  if (!read_pairs(r, p.annotations, limits) || !read_pairs(r, of_event, limits)) return false;
  if (auto* e = std::get_if<Event>(&o.payload)) e->annotations = std::move(of_event);
  if (auto* s = std::get_if<ObjectState>(&o.payload); s && object_ids) {
    std::uint64_t object = 0;
    if (!r.u64(object)) return false;
    s->object = ObjectId{object};
  }
  return true;
}

}  // namespace

// ============================================================================
// Binary serialization
// ============================================================================

Result<std::vector<std::uint8_t>> serialize_trace_binary(const Trace& trace) {
  if (const Error e = check_writable(trace); !e.ok()) return Result<std::vector<std::uint8_t>>{e};
  BinaryWriter w;
  w.u32(kTraceMagic);
  w.u32(kTraceFormatVersion);
  w.u32(1);          // little-endian
  w.u32(kFlagFullRecords | kFlagObjectIds);
  w.u64(static_cast<std::uint64_t>(trace.records.size()));
  w.u64(trace.session == SessionId{} ? 0 : trace.session.value());
  w.u64(trace.id == TraceId{} ? 0 : trace.id.value());
  w.blob(trace.format);
  w.blob(trace.capture_machine);
  w.blob(trace.capture_toolchain);
  w.blob(trace.capture_os);
  w.blob(trace.capture_arch);
  w.blob(trace.capture_mechanism);
  w.u32(static_cast<std::uint32_t>(trace.annotations.size()));
  for (const auto& a : trace.annotations) { w.blob(a.key); w.blob(a.value); }

  for (const auto& rec : trace.records) {
    const Observation& o = rec.observation;
    w.u64(o.id == ObservationId{} ? 0 : o.id.value());
    w.u64(o.source == SourceId{} ? 0 : o.source.value());
    w.i64(o.timestamp.monotonic.nanoseconds());
    w.u8(o.timestamp.wall ? 1 : 0);
    w.i64(o.timestamp.wall ? o.timestamp.wall->nanoseconds() : 0);
    w.i64(o.timestamp.sequence.value());
    w.u64(o.domain == DomainId{} ? 0 : o.domain.value());
    w.i64(static_cast<std::int64_t>(o.domain_kind));
    w.u64(o.generation == Generation{} ? 0 : o.generation.value());
    w.u64(o.epoch == Epoch{} ? 0 : o.epoch.value());
    auto woptid = [&](const auto& opt) { w.u8(opt ? 1 : 0); w.u64(opt ? opt->value() : 0); };
    woptid(o.object); woptid(o.process); woptid(o.device); woptid(o.worker);
    w.i64(static_cast<std::int64_t>(o.provenance.mechanism));
    w.u8(o.provenance.wall_clock_trusted ? 1 : 0);
    w.u8(o.provenance.confidence.valid() ? 1 : 0);
    w.f64(o.provenance.confidence.valid() ? o.provenance.confidence.score() : 0.0);
    w.ostr(o.provenance.source_name);
    bool pm = o.provenance.machine_id.has_value();
    w.u8(pm ? 1 : 0);
    if (pm) w.blob(*o.provenance.machine_id);

    const std::size_t pi = o.payload.index();
    w.u8(static_cast<std::uint8_t>(pi));
    if (const auto* ms = std::get_if<MetricSample>(&o.payload)) {
      const std::size_t mi = ms->index();
      w.u8(static_cast<std::uint8_t>(mi));
      if (const auto* g = std::get_if<GaugeSample>(ms)) {
        w.i64(static_cast<std::int64_t>(g->kind)); w.odou(g->value);
      } else if (const auto* c = std::get_if<CounterSample>(ms)) {
        w.i64(static_cast<std::int64_t>(c->kind)); w.u8(c->value ? 1 : 0); w.u64(c->value ? *c->value : 0); w.u8(c->reset ? 1 : 0);
      } else if (const auto* d = std::get_if<DistributionSample>(ms)) {
        w.i64(static_cast<std::int64_t>(d->kind));
        const DistributionSummary& s = d->summary;
        w.u8(s.count ? 1 : 0); w.u64(s.count ? *s.count : 0);
        w.odou(s.mean); w.odou(s.min); w.odou(s.max); w.odou(s.p50); w.odou(s.p90); w.odou(s.p95); w.odou(s.p99);
      }
    } else if (const auto* e = std::get_if<Event>(&o.payload)) {
      w.i64(static_cast<std::int64_t>(e->type));
      w.i64(static_cast<std::int64_t>(e->severity));
      w.i64(static_cast<std::int64_t>(e->source));
      bool em = e->message.has_value();
      w.u8(em ? 1 : 0); if (em) w.blob(*e->message);
    } else if (const auto* ds = std::get_if<DomainState>(&o.payload)) {
      w.u64(ds->domain == DomainId{} ? 0 : ds->domain.value());
      const DomainCapacity& cap = ds->capacity;
      w.ou64(cap.physical); w.ou64(cap.governed); w.ou64(cap.committed); w.ou64(cap.reserved);
      w.ou64(cap.allocated); w.ou64(cap.live); w.ou64(cap.available); w.ou64(cap.cached);
      w.ou64(cap.pinned); w.ou64(cap.mapped);
    } else if (const auto* os = std::get_if<ObjectState>(&o.payload)) {
      w.i64(static_cast<std::int64_t>(os->kind)); w.ou64(os->size); w.ou64(os->resident);
    } else if (const auto* rs = std::get_if<ResidencyState>(&o.payload)) {
      w.ou64(rs->resident); w.ou64(rs->total);
    } else if (const auto* ps = std::get_if<PressureState>(&o.payload)) {
      w.odou(ps->level); w.ou64(ps->available);
    } else if (const auto* ts = std::get_if<TransferState>(&o.payload)) {
      w.ou64(ts->moved); w.u8(ts->duration ? 1 : 0); w.i64(ts->duration ? ts->duration->nanoseconds() : 0);
    } else if (const auto* as = std::get_if<AllocationState>(&o.payload)) {
      w.ou64(as->allocated); w.ou64(as->freed); w.ou64(as->alloc_count); w.ou64(as->free_count);
    } else if (const auto* rc = std::get_if<ReclaimState>(&o.payload)) {
      w.ou64(rc->reclaimed); w.ou64(rc->event_count);
    } else if (const auto* cs = std::get_if<CacheState>(&o.payload)) {
      w.ou64(cs->resident); w.ou64(cs->evicted); w.ou64(cs->evict_count);
    } else if (const auto* sys = std::get_if<SystemState>(&o.payload)) {
      w.ou64(sys->total_physical); w.ou64(sys->total_available); w.ou64(sys->total_committed); w.ou64(sys->total_paged_pool);
    }

    w.u32(static_cast<std::uint32_t>(o.annotations.size()));
    for (const auto& a : o.annotations) { w.blob(a.key); w.blob(a.value); }
    write_rest(w, o);
  }

  std::vector<std::uint8_t> body = w.data();
  const std::uint32_t crc = crc32(body.data(), body.size());
  BinaryWriter tw;
  tw.u32(crc);
  const auto& crcbytes = tw.data();
  body.insert(body.end(), crcbytes.begin(), crcbytes.end());
  return ok(std::move(body));
}

Result<Trace> deserialize_trace_binary(const std::uint8_t* data, std::size_t size,
                                       const TraceLimits& asked) {
  const TraceLimits limits = tightened(asked);
  if (data == nullptr || size < kHeaderSize) {
    return fail<Trace>(ErrorCode::kMalformedInput, "trace too small");
  }
  // Validate the header (magic/version) before computing the checksum, so that
  // malformed or wrong-format input is rejected with a meaningful code.
  {
    BinaryReader head(data, size);
    std::uint32_t magic = 0, version = 0, endian = 0, reserved = 0;
    if (!head.u32(magic) || !head.u32(version) || !head.u32(endian) ||
        !head.u32(reserved)) {
      return fail<Trace>(ErrorCode::kMalformedInput, "bad header");
    }
    if (magic != kTraceMagic) {
      return fail<Trace>(ErrorCode::kInvalidTrace, "bad magic");
    }
    if (version != kTraceFormatVersion) {
      return fail<Trace>(ErrorCode::kUnsupportedVersion, "unsupported version");
    }
  }
  // Verify checksum over body (excludes trailing 4-byte crc).
  if (size < kHeaderSize + 4) return fail<Trace>(ErrorCode::kMalformedInput, "trace missing checksum");
  const std::uint32_t expect = crc32(data, size - 4);
  std::uint32_t stored = 0;
  { BinaryReader cr(data + size - 4, 4); (void)cr.u32(stored); }
  if (expect != stored) return fail<Trace>(ErrorCode::kCorruption, "trace checksum mismatch");

  // The body is everything before the checksum: the checksum's own bytes are
  // never record data.
  BinaryReader r(data, size - 4);
  std::uint32_t magic = 0, version = 0, endian = 0, reserved = 0;
  if (!r.u32(magic) || !r.u32(version) || !r.u32(endian) || !r.u32(reserved)) {
    return fail<Trace>(ErrorCode::kMalformedInput, "bad header");
  }
  if (magic != kTraceMagic) return fail<Trace>(ErrorCode::kInvalidTrace, "bad magic");
  if (version != kTraceFormatVersion) return fail<Trace>(ErrorCode::kUnsupportedVersion, "unsupported version");
  // Every field is decoded little-endian, so that is the only flag accepted.
  if (endian != 1) return fail<Trace>(ErrorCode::kIncompatibleVersion, "unsupported byte order");
  if (reserved != 0 && reserved != kFlagFullRecords && reserved != (kFlagFullRecords | kFlagObjectIds)) return fail<Trace>(ErrorCode::kIncompatibleVersion, "unknown header flags");
  std::uint64_t count = 0;
  if (!r.u64(count) || count > limits.max_records) {
    return fail<Trace>(ErrorCode::kBoundExceeded, "record count bound");
  }
  Trace trace;
  trace.version = version;
  trace.little_endian = (endian != 0);
  std::uint64_t session = 0, tid = 0;
  if (!r.u64(session) || !r.u64(tid)) return fail<Trace>(ErrorCode::kMalformedInput, "bad ids");
  trace.session = SessionId{session};
  trace.id = TraceId{tid};
  if (!r.blob(trace.format, limits.max_string_bytes) || !r.blob(trace.capture_machine, limits.max_string_bytes) ||
      !r.blob(trace.capture_toolchain, limits.max_string_bytes) || !r.blob(trace.capture_os, limits.max_string_bytes) ||
      !r.blob(trace.capture_arch, limits.max_string_bytes) || !r.blob(trace.capture_mechanism, limits.max_string_bytes)) {
    return fail<Trace>(ErrorCode::kMalformedInput, "bad metadata");
  }
  std::uint32_t ann = 0;
  if (!r.u32(ann) || ann > limits.max_annotation_count) return fail<Trace>(ErrorCode::kBoundExceeded, "annotation bound");
  for (std::uint32_t i = 0; i < ann; ++i) {
    Annotation a;
    if (!r.blob(a.key, limits.max_annotation_bytes) || !r.blob(a.value, limits.max_annotation_bytes)) return fail<Trace>(ErrorCode::kMalformedInput, "bad annotation");
    trace.annotations.push_back(std::move(a));
  }

  for (std::uint64_t k = 0; k < count; ++k) {
    TraceRecord rec;
    Observation& o = rec.observation;
    std::uint64_t id = 0, src = 0, dom = 0, gen = 0, ep = 0;
    std::int64_t mono = 0, wall = 0, seq = 0;
    std::uint8_t wp = 0;
    if (!r.u64(id) || !r.u64(src) || !r.i64(mono) || !r.u8(wp) || !r.i64(wall) ||
        !r.i64(seq) || !r.u64(dom)) {
      return fail<Trace>(ErrorCode::kMalformedInput, "bad record core");
    }
    std::int64_t dk = 0;
    if (!r.i64(dk)) return fail<Trace>(ErrorCode::kMalformedInput, "bad domain_kind");
    if (!r.u64(gen) || !r.u64(ep)) {
      return fail<Trace>(ErrorCode::kMalformedInput, "bad generation/epoch");
    }
    if (mono < 0) return fail<Trace>(ErrorCode::kInvalidTimestamp, "negative monotonic timestamp");
    if (!enum_in_range(dk, DomainKind::kUserDefined)) return fail<Trace>(ErrorCode::kInvalidEnum, "bad domain_kind");
    o.id = ObservationId{id};
    o.source = SourceId{src};
    o.timestamp.monotonic = MonotonicTimestamp{mono};
    if (wp) o.timestamp.wall = WallTimestamp{wall};
    o.timestamp.sequence = SequenceNo{seq};
    o.domain = DomainId{dom};
    o.domain_kind = static_cast<DomainKind>(dk);
    o.generation = Generation{gen};
    o.epoch = Epoch{ep};

    std::uint8_t opr = 0, ppr = 0, dpr = 0, wpr = 0;
    std::uint64_t ov = 0, pv = 0, dv = 0, wv = 0;
    if (!r.u8(opr) || !r.u64(ov) || !r.u8(ppr) || !r.u64(pv) || !r.u8(dpr) ||
        !r.u64(dv) || !r.u8(wpr) || !r.u64(wv)) {
      return fail<Trace>(ErrorCode::kMalformedInput, "bad context ids");
    }
    if (opr) o.object = ObjectId{ov};
    if (ppr) o.process = ProcessId{pv};
    if (dpr) o.device = DeviceId{dv};
    if (wpr) o.worker = WorkerId{wv};
    std::int64_t mech = 0;
    std::uint8_t wt = 0, cp = 0;
    double conf = 0;
    if (!r.i64(mech) || !r.u8(wt) || !r.u8(cp) || !r.f64(conf)) return fail<Trace>(ErrorCode::kMalformedInput, "bad provenance");
    if (!enum_in_range(mech, ObservationMechanism::kExternal)) return fail<Trace>(ErrorCode::kInvalidEnum, "bad mechanism");
    if (cp && !(conf >= 0.0 && conf <= 1.0)) return fail<Trace>(ErrorCode::kMalformedInput, "bad confidence");
    o.provenance.mechanism = static_cast<ObservationMechanism>(mech);
    o.provenance.wall_clock_trusted = (wt != 0);
    if (cp) o.provenance.confidence = Confidence{conf};
    bool present = false;
    if (!r.ostr(o.provenance.source_name, present, limits.max_string_bytes)) return fail<Trace>(ErrorCode::kMalformedInput, "bad source_name");
    std::uint8_t pmp = 0;
    if (!r.u8(pmp)) return fail<Trace>(ErrorCode::kMalformedInput, "bad machine_id flag");
    if (pmp) { std::string mi; if (!r.blob(mi, limits.max_string_bytes)) return fail<Trace>(ErrorCode::kMalformedInput, "bad machine_id"); o.provenance.machine_id = std::move(mi); }

    std::uint8_t tag = 0;
    if (!r.u8(tag)) return fail<Trace>(ErrorCode::kMalformedInput, "bad payload tag");
    const std::size_t pi = static_cast<std::size_t>(tag);
    if (pi > 11) return fail<Trace>(ErrorCode::kInvalidEnum, "unknown payload tag");
    switch (pi) {
      case 0: o.payload = std::monostate{}; break;
      case 1: { std::uint8_t mt = 0; if (!r.u8(mt)) return fail<Trace>(ErrorCode::kMalformedInput, "bad metric tag");
        if (mt == 0) { GaugeSample g; std::int64_t kind=0; if(!r.i64(kind)) return fail<Trace>(ErrorCode::kMalformedInput,"bad gauge kind"); if(!memory_kind_ok(kind)) return fail<Trace>(ErrorCode::kInvalidEnum,"bad gauge kind"); g.kind=static_cast<MemoryKind>(kind); if(!r.odou(g.value)) return fail<Trace>(ErrorCode::kMalformedInput,"bad gauge value"); o.payload=g; }
        else if (mt == 1) { CounterSample c; std::int64_t kind=0; std::uint8_t rp=0,res=0; std::uint64_t v=0; if(!r.i64(kind)||!r.u8(rp)||!r.u64(v)||!r.u8(res)) return fail<Trace>(ErrorCode::kMalformedInput,"bad counter"); if(!memory_kind_ok(kind)) return fail<Trace>(ErrorCode::kInvalidEnum,"bad counter kind"); c.kind=static_cast<MemoryKind>(kind); if(rp)c.value=v; c.reset=(res!=0); o.payload=c; }
        else if (mt == 2) { DistributionSample d; std::int64_t kind=0; std::uint8_t cp2=0; std::uint64_t cnt=0; if(!r.i64(kind)||!r.u8(cp2)||!r.u64(cnt)) return fail<Trace>(ErrorCode::kMalformedInput,"bad dist"); if(!memory_kind_ok(kind)) return fail<Trace>(ErrorCode::kInvalidEnum,"bad dist kind"); d.kind=static_cast<MemoryKind>(kind); if(cp2)d.summary.count=cnt; if(!r.odou(d.summary.mean)||!r.odou(d.summary.min)||!r.odou(d.summary.max)||!r.odou(d.summary.p50)||!r.odou(d.summary.p90)||!r.odou(d.summary.p95)||!r.odou(d.summary.p99)) return fail<Trace>(ErrorCode::kMalformedInput,"bad dist fields"); o.payload=d; }
        else return fail<Trace>(ErrorCode::kInvalidEnum, "bad metric sub-tag"); break; }
      case 2: { Event e; std::int64_t et=0,es=0,esr=0; std::uint8_t m=0; if(!r.i64(et)||!r.i64(es)||!r.i64(esr)||!r.u8(m)) return fail<Trace>(ErrorCode::kMalformedInput,"bad event"); if(!enum_in_range(et, EventType::kOther)||!enum_in_range(es, EventSeverity::kCritical)||!enum_in_range(esr, EventSource::kSystem)) return fail<Trace>(ErrorCode::kInvalidEnum,"bad event enum"); e.type=static_cast<EventType>(et); e.severity=static_cast<EventSeverity>(es); e.source=static_cast<EventSource>(esr); if(m){ std::string msg; if(!r.blob(msg, limits.max_string_bytes)) return fail<Trace>(ErrorCode::kMalformedInput,"bad event msg"); e.message=std::move(msg); } o.payload=e; break; }
      case 3: { DomainState ds; std::uint64_t ddom=0; if(!r.u64(ddom)) return fail<Trace>(ErrorCode::kMalformedInput,"bad domain state"); ds.domain=DomainId{ddom}; DomainCapacity cap; if(!r.ou64(cap.physical)||!r.ou64(cap.governed)||!r.ou64(cap.committed)||!r.ou64(cap.reserved)||!r.ou64(cap.allocated)||!r.ou64(cap.live)||!r.ou64(cap.available)||!r.ou64(cap.cached)||!r.ou64(cap.pinned)||!r.ou64(cap.mapped)) return fail<Trace>(ErrorCode::kMalformedInput,"bad domain capacity"); ds.capacity=cap; o.payload=ds; break; }
      case 4: { ObjectState os; std::int64_t kind=0; if(!r.i64(kind)) return fail<Trace>(ErrorCode::kMalformedInput,"bad object"); if(!memory_kind_ok(kind)) return fail<Trace>(ErrorCode::kInvalidEnum,"bad object kind"); os.kind=static_cast<MemoryKind>(kind); if(!r.ou64(os.size)||!r.ou64(os.resident)) return fail<Trace>(ErrorCode::kMalformedInput,"bad object fields"); o.payload=os; break; }
      case 5: { ResidencyState rs; if(!r.ou64(rs.resident)||!r.ou64(rs.total)) return fail<Trace>(ErrorCode::kMalformedInput,"bad residency"); o.payload=rs; break; }
      case 6: { PressureState ps; if(!r.odou(ps.level)||!r.ou64(ps.available)) return fail<Trace>(ErrorCode::kMalformedInput,"bad pressure"); o.payload=ps; break; }
      case 7: { TransferState ts; if(!r.ou64(ts.moved)) return fail<Trace>(ErrorCode::kMalformedInput,"bad transfer"); std::uint8_t dp=0; std::int64_t dn=0; if(!r.u8(dp)||!r.i64(dn)) return fail<Trace>(ErrorCode::kMalformedInput,"bad transfer dur"); if(dp && dn < 0) return fail<Trace>(ErrorCode::kInvalidTimestamp,"negative transfer duration"); if(dp) ts.duration=Duration{dn}; o.payload=ts; break; }
      case 8: { AllocationState as; if(!r.ou64(as.allocated)||!r.ou64(as.freed)||!r.ou64(as.alloc_count)||!r.ou64(as.free_count)) return fail<Trace>(ErrorCode::kMalformedInput,"bad alloc"); o.payload=as; break; }
      case 9: { ReclaimState rc; if(!r.ou64(rc.reclaimed)||!r.ou64(rc.event_count)) return fail<Trace>(ErrorCode::kMalformedInput,"bad reclaim"); o.payload=rc; break; }
      case 10: { CacheState cs; if(!r.ou64(cs.resident)||!r.ou64(cs.evicted)||!r.ou64(cs.evict_count)) return fail<Trace>(ErrorCode::kMalformedInput,"bad cache"); o.payload=cs; break; }
      case 11: { SystemState sys; if(!r.ou64(sys.total_physical)||!r.ou64(sys.total_available)||!r.ou64(sys.total_committed)||!r.ou64(sys.total_paged_pool)) return fail<Trace>(ErrorCode::kMalformedInput,"bad system"); o.payload=sys; break; }
    }
    std::uint32_t oann = 0;
    if (!r.u32(oann) || oann > limits.max_annotation_count) return fail<Trace>(ErrorCode::kBoundExceeded, "observation annotation bound");
    for (std::uint32_t i = 0; i < oann; ++i) {
      Annotation a;
      if (!r.blob(a.key, limits.max_annotation_bytes) || !r.blob(a.value, limits.max_annotation_bytes)) return fail<Trace>(ErrorCode::kMalformedInput, "bad obs annotation");
      o.annotations.push_back(std::move(a));
    }
    if (reserved != 0 && !read_rest(r, o, limits, (reserved & kFlagObjectIds) != 0)) return fail<Trace>(ErrorCode::kMalformedInput, "bad record details");
    trace.records.push_back(std::move(rec));
  }
  if (!r.empty()) {
    return fail<Trace>(ErrorCode::kMalformedInput, "trailing data after the last record");
  }
  return ok(std::move(trace));
}



// ============================================================================
// JSON trace encoding
// ============================================================================

namespace {

struct JsonNode {
  enum class K { Null, Bool, Num, Str, Arr, Obj };
  K kind = K::Null;
  bool b = false;
  double num = 0.0;
  // A number written without a fraction or an exponent is also kept exactly, as
  // a sign and a magnitude: 64-bit ids, timestamps and byte counts stop fitting
  // a double once they pass 2^53.
  bool integral = false;
  bool negative = false;
  std::uint64_t magnitude = 0;
  std::string str;
  std::vector<JsonNode> arr;
  std::vector<std::pair<std::string, JsonNode>> obj;

  static JsonNode make_obj() { JsonNode n; n.kind = K::Obj; return n; }
  static JsonNode make_arr() { JsonNode n; n.kind = K::Arr; return n; }
};

std::string json_esc(std::string_view s) {
  std::ostringstream os;
  for (char c : s) {
    switch (c) {
      case '"': os << "\\\""; break;
      case '\\': os << "\\\\"; break;
      case '\n': os << "\\n"; break;
      case '\r': os << "\\r"; break;
      case '\t': os << "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
          os << buf;
        } else {
          os << c;
        }
    }
  }
  return os.str();
}

std::string json_num(double v) {
  if (!std::isfinite(v)) return "null";
  // The shortest text that reads back as the same value, in any locale.
  char text[32];
  const auto end = std::to_chars(text, text + sizeof(text), v).ptr;
  return std::string(text, end);
}

void emit(const JsonNode& n, std::ostringstream& os) {
  switch (n.kind) {
    case JsonNode::K::Null: os << "null"; break;
    case JsonNode::K::Bool: os << (n.b ? "true" : "false"); break;
    case JsonNode::K::Num:
      if (n.integral) {
        if (n.negative && n.magnitude != 0) os << "-";
        os << n.magnitude;
      } else {
        os << json_num(n.num);
      }
      break;
    case JsonNode::K::Str:
      os << "\"" << json_esc(n.str) << "\"";
      break;
    case JsonNode::K::Arr: {
      os << "[";
      bool first = true;
      for (const auto& e : n.arr) {
        if (!first) os << ",";
        first = false;
        emit(e, os);
      }
      os << "]";
      break;
    }
    case JsonNode::K::Obj: {
      os << "{";
      bool first = true;
      for (const auto& kv : n.obj) {
        if (!first) os << ",";
        first = false;
        os << "\"" << json_esc(kv.first) << "\":";
        emit(kv.second, os);
      }
      os << "}";
      break;
    }
  }
}

class JsonParser {
 public:
  explicit JsonParser(std::string_view s) : s_(s) {}

  Result<JsonNode> parse() {
    skip_ws();
    JsonNode v;
    auto r = parse_value(v);
    if (!r.ok()) return r;
    skip_ws();
    if (pos_ != s_.size()) {
      return fail<JsonNode>(ErrorCode::kMalformedInput, "trailing JSON data");
    }
    return ok(std::move(v));
  }

 private:
  // The parser recurses once per nesting level, so the nesting it accepts is
  // bounded. A trace nests five levels deep.
  static constexpr std::size_t kMaxDepth = 64;

  void skip_ws() {
    while (pos_ < s_.size()) {
      const char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
      else break;
    }
  }
  Result<JsonNode> parse_value(JsonNode& out) {
    if (pos_ >= s_.size()) return fail<JsonNode>(ErrorCode::kMalformedInput, "eof in value");
    const char c = s_[pos_];
    if (c == '{' || c == '[') {
      if (depth_ >= kMaxDepth) {
        return fail<JsonNode>(ErrorCode::kBoundExceeded, "JSON nesting too deep");
      }
      ++depth_;
      auto r = (c == '{') ? parse_obj(out) : parse_arr(out);
      --depth_;
      return r;
    }
    if (c == '\"') return parse_str(out);
    if (c == 't') return parse_lit("true", true, out);
    if (c == 'f') return parse_lit("false", false, out);
    if (c == 'n') return parse_lit("null", false, out);
    return parse_num(out);
  }
  Result<JsonNode> parse_lit(const char* lit, bool boolv, JsonNode& out) {
    const std::size_t n = std::char_traits<char>::length(lit);
    if (pos_ + n > s_.size() || s_.substr(pos_, n) != lit) {
      return fail<JsonNode>(ErrorCode::kMalformedInput, "bad literal");
    }
    pos_ += n;
    if (std::string_view(lit) == "null") { out.kind = JsonNode::K::Null; return ok(JsonNode{}); }
    out.kind = JsonNode::K::Bool;
    out.b = boolv;
    return ok(JsonNode{});
  }
  Result<JsonNode> parse_num(JsonNode& out) {
    const std::size_t start = pos_;
    bool whole = true;
    if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
    if (pos_ < s_.size() && s_[pos_] == '0') { ++pos_; }
    else {
      if (pos_ >= s_.size() || s_[pos_] < '1' || s_[pos_] > '9') {
        return fail<JsonNode>(ErrorCode::kMalformedInput, "bad number");
      }
      while (pos_ < s_.size() && (s_[pos_] >= '0' && s_[pos_] <= '9')) ++pos_;
    }
    if (pos_ < s_.size() && s_[pos_] == '.') {
      whole = false;
      ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        return fail<JsonNode>(ErrorCode::kMalformedInput, "bad fraction");
      }
      while (pos_ < s_.size() && (s_[pos_] >= '0' && s_[pos_] <= '9')) ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      whole = false;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        return fail<JsonNode>(ErrorCode::kMalformedInput, "bad exponent");
      }
      while (pos_ < s_.size() && (s_[pos_] >= '0' && s_[pos_] <= '9')) ++pos_;
    }
    const std::string text(s_.data() + start, pos_ - start);
    out.kind = JsonNode::K::Num;
    if (std::from_chars(text.data(), text.data() + text.size(), out.num).ec != std::errc()) {
      return fail<JsonNode>(ErrorCode::kMalformedInput, "number overflow");
    }
    if (whole) {
      // Keep the exact value of a whole number that fits 64 bits.
      const bool neg = text[0] == '-';
      std::uint64_t magnitude = 0;
      bool fits = true;
      for (std::size_t i = neg ? 1 : 0; i < text.size(); ++i) {
        const std::uint64_t digit = static_cast<std::uint64_t>(text[i] - '0');
        if (magnitude > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
          fits = false;
          break;
        }
        magnitude = magnitude * 10 + digit;
      }
      if (fits) {
        out.integral = true;
        out.negative = neg;
        out.magnitude = magnitude;
      }
    }
    return ok(JsonNode{});
  }
  bool hex4(unsigned& code) {
    if (pos_ + 4 > s_.size()) return false;
    code = 0;
    for (int i = 0; i < 4; ++i) {
      const char h = s_[pos_++];
      code <<= 4;
      if (h >= '0' && h <= '9') code |= static_cast<unsigned>(h - '0');
      else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned>(h - 'a' + 10);
      else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned>(h - 'A' + 10);
      else return false;
    }
    return true;
  }
  Result<JsonNode> parse_str(JsonNode& out) {
    if (pos_ >= s_.size() || s_[pos_] != '\"') {
      return fail<JsonNode>(ErrorCode::kMalformedInput, "expected string");
    }
    ++pos_;
    std::string val;
    while (pos_ < s_.size()) {
      const char c = s_[pos_++];
      if (c == '\"') { out.kind = JsonNode::K::Str; out.str = std::move(val); return ok(JsonNode{}); }
      if (static_cast<unsigned char>(c) < 0x20) {
        return fail<JsonNode>(ErrorCode::kMalformedInput, "control character in string");
      }
      if (c == '\\') {
        if (pos_ >= s_.size()) return fail<JsonNode>(ErrorCode::kMalformedInput, "bad escape");
        const char e = s_[pos_++];
        switch (e) {
          case 'n': val += '\n'; break;
          case 't': val += '\t'; break;
          case 'r': val += '\r'; break;
          case '\\': val += '\\'; break;
          case '\"': val += '\"'; break;
          case '/': val += '/'; break;
          case 'b': val += '\b'; break;
          case 'f': val += '\f'; break;
          case 'u': {
            unsigned code = 0;
            if (!hex4(code)) return fail<JsonNode>(ErrorCode::kMalformedInput, "bad unicode");
            if (code >= 0xD800 && code <= 0xDBFF) {
              // A high surrogate is only half of a character: the low half
              // has to follow as its own escape.
              unsigned low = 0;
              if (pos_ + 2 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                return fail<JsonNode>(ErrorCode::kMalformedInput, "unpaired surrogate");
              }
              pos_ += 2;
              if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) {
                return fail<JsonNode>(ErrorCode::kMalformedInput, "unpaired surrogate");
              }
              code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            } else if (code >= 0xDC00 && code <= 0xDFFF) {
              return fail<JsonNode>(ErrorCode::kMalformedInput, "unpaired surrogate");
            }
            if (code < 0x80) val += static_cast<char>(code);
            else if (code < 0x800) {
              val += static_cast<char>(0xC0 | (code >> 6));
              val += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
              val += static_cast<char>(0xE0 | (code >> 12));
              val += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
              val += static_cast<char>(0x80 | (code & 0x3F));
            } else {
              val += static_cast<char>(0xF0 | (code >> 18));
              val += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
              val += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
              val += static_cast<char>(0x80 | (code & 0x3F));
            }
            break;
          }
          default: return fail<JsonNode>(ErrorCode::kMalformedInput, "bad escape char");
        }
      } else {
        val += c;
      }
    }
    return fail<JsonNode>(ErrorCode::kMalformedInput, "unterminated string");
  }
  Result<JsonNode> parse_obj(JsonNode& out) {
    out.kind = JsonNode::K::Obj;
    ++pos_;  // {
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return ok(JsonNode{}); }
    while (true) {
      skip_ws();
      JsonNode key;
      auto kr = parse_str(key);
      if (!kr.ok()) return kr;
      if (key.kind != JsonNode::K::Str) return fail<JsonNode>(ErrorCode::kMalformedInput, "object key");
      skip_ws();
      if (pos_ >= s_.size() || s_[pos_] != ':') return fail<JsonNode>(ErrorCode::kMalformedInput, "expected colon");
      ++pos_;
      skip_ws();
      JsonNode val;
      auto vr = parse_value(val);
      if (!vr.ok()) return vr;
      out.obj.emplace_back(std::move(key.str), std::move(val));
      skip_ws();
      if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
      if (pos_ < s_.size() && s_[pos_] == '}') { ++pos_; return ok(JsonNode{}); }
      return fail<JsonNode>(ErrorCode::kMalformedInput, "object malformed");
    }
  }
  Result<JsonNode> parse_arr(JsonNode& out) {
    out.kind = JsonNode::K::Arr;
    ++pos_;  // [
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return ok(JsonNode{}); }
    while (true) {
      skip_ws();
      JsonNode val;
      auto vr = parse_value(val);
      if (!vr.ok()) return vr;
      out.arr.push_back(std::move(val));
      skip_ws();
      if (pos_ < s_.size() && s_[pos_] == ',') { ++pos_; continue; }
      if (pos_ < s_.size() && s_[pos_] == ']') { ++pos_; return ok(JsonNode{}); }
      return fail<JsonNode>(ErrorCode::kMalformedInput, "array malformed");
    }
  }
  std::string_view s_;
  std::size_t pos_ = 0;
  std::size_t depth_ = 0;
};

}  // namespace



// ============================================================================
// JSON serialize / deserialize (strict)
// ============================================================================

namespace {

JsonNode j_num(double v) { JsonNode n; n.kind = JsonNode::K::Num; n.num = v; return n; }
JsonNode j_str(std::string s) { JsonNode n; n.kind = JsonNode::K::Str; n.str = std::move(s); return n; }
JsonNode j_bool(bool b) { JsonNode n; n.kind = JsonNode::K::Bool; n.b = b; return n; }
JsonNode j_null() { return JsonNode{}; }
JsonNode j_uint(std::uint64_t v) {
  JsonNode n = j_num(static_cast<double>(v));
  n.integral = true;
  n.magnitude = v;
  return n;
}
JsonNode j_int(std::int64_t v) {
  // The magnitude is taken in unsigned arithmetic so the most negative value
  // has one.
  JsonNode n = j_uint(v < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(v)
                            : static_cast<std::uint64_t>(v));
  n.negative = v < 0;
  n.num = static_cast<double>(v);
  return n;
}

// Split a domain/kind to its string name.
std::string payload_type_name(std::size_t idx) {
  switch (idx) {
    case 0: return "none";
    case 1: return "metric";
    case 2: return "event";
    case 3: return "domain_state";
    case 4: return "object_state";
    case 5: return "residency_state";
    case 6: return "pressure_state";
    case 7: return "transfer_state";
    case 8: return "allocation_state";
    case 9: return "reclaim_state";
    case 10: return "cache_state";
    case 11: return "system_state";
  }
  return "none";
}

template <typename List>
JsonNode j_pairs(const List& list) {
  JsonNode out = JsonNode::make_arr();
  for (const auto& [key, value] : list) {
    JsonNode pair = JsonNode::make_obj();
    pair.obj.emplace_back("k", j_str(key));
    pair.obj.emplace_back("v", j_str(value));
    out.arr.push_back(std::move(pair));
  }
  return out;
}

JsonNode build_payload(const Observation& o) {
  const std::size_t pi = o.payload.index();
  JsonNode node = JsonNode::make_obj();
  const auto addnum = [&](const char* k, const std::optional<std::uint64_t>& v) {
    node.obj.emplace_back(k, v ? j_uint(*v) : j_null());
  };
  node.obj.emplace_back("type", j_str(payload_type_name(pi)));
  if (const auto* ms = std::get_if<MetricSample>(&o.payload)) {
    if (const auto* g = std::get_if<GaugeSample>(ms)) {
      node.obj.emplace_back("mtype", j_str("gauge"));
      node.obj.emplace_back("kind", j_str(to_string(g->kind)));
      node.obj.emplace_back("value", g->value ? j_num(*g->value) : j_null());
    } else if (const auto* c = std::get_if<CounterSample>(ms)) {
      node.obj.emplace_back("mtype", j_str("counter"));
      node.obj.emplace_back("kind", j_str(to_string(c->kind)));
      node.obj.emplace_back("value", c->value ? j_uint(*c->value) : j_null());
      node.obj.emplace_back("reset", j_bool(c->reset));
    } else if (const auto* d = std::get_if<DistributionSample>(ms)) {
      node.obj.emplace_back("mtype", j_str("distribution"));
      node.obj.emplace_back("kind", j_str(to_string(d->kind)));
      const DistributionSummary& s = d->summary;
      node.obj.emplace_back("mean", s.mean ? j_num(*s.mean) : j_null());
      node.obj.emplace_back("min", s.min ? j_num(*s.min) : j_null());
      node.obj.emplace_back("max", s.max ? j_num(*s.max) : j_null());
      node.obj.emplace_back("p50", s.p50 ? j_num(*s.p50) : j_null());
      node.obj.emplace_back("p90", s.p90 ? j_num(*s.p90) : j_null());
      node.obj.emplace_back("p95", s.p95 ? j_num(*s.p95) : j_null());
      node.obj.emplace_back("p99", s.p99 ? j_num(*s.p99) : j_null());
      node.obj.emplace_back("count", s.count ? j_uint(*s.count) : j_null());
    }
  } else if (const auto* e = std::get_if<Event>(&o.payload)) {
    node.obj.emplace_back("etype", j_str(to_string(e->type)));
    node.obj.emplace_back("severity", j_str(to_string(e->severity)));
    node.obj.emplace_back("esource", j_str(to_string(e->source)));
    node.obj.emplace_back("message", e->message ? j_str(*e->message) : j_null());
    if (!e->annotations.empty()) node.obj.emplace_back("annotations", j_pairs(e->annotations));
  } else if (const auto* ds = std::get_if<DomainState>(&o.payload)) {
    node.obj.emplace_back("domain", j_uint(ds->domain.value()));
    const DomainCapacity& cap = ds->capacity;
    auto addcap = [&](const char* k, std::optional<Bytes> v) {
      node.obj.emplace_back(k, v ? j_uint(*v) : j_null());
    };
    addcap("physical", cap.physical); addcap("governed", cap.governed);
    addcap("committed", cap.committed); addcap("reserved", cap.reserved);
    addcap("allocated", cap.allocated); addcap("live", cap.live);
    addcap("available", cap.available); addcap("cached", cap.cached);
    addcap("pinned", cap.pinned); addcap("mapped", cap.mapped);
  } else if (const auto* ps = std::get_if<PressureState>(&o.payload)) {
    node.obj.emplace_back("level", ps->level ? j_num(*ps->level) : j_null());
    node.obj.emplace_back("available", ps->available ? j_uint(*ps->available) : j_null());
  } else if (const auto* os = std::get_if<ObjectState>(&o.payload)) {
    if (os->object.valid()) node.obj.emplace_back("object", j_uint(os->object.value()));
    node.obj.emplace_back("kind", j_str(to_string(os->kind)));
    addnum("size", os->size); addnum("resident", os->resident);
  } else if (const auto* rs = std::get_if<ResidencyState>(&o.payload)) {
    addnum("resident", rs->resident); addnum("total", rs->total);
  } else if (const auto* ts = std::get_if<TransferState>(&o.payload)) {
    addnum("moved", ts->moved);
    node.obj.emplace_back("duration", ts->duration ? j_int(ts->duration->nanoseconds()) : j_null());
  } else if (const auto* as = std::get_if<AllocationState>(&o.payload)) {
    addnum("allocated", as->allocated); addnum("freed", as->freed);
    addnum("alloc_count", as->alloc_count); addnum("free_count", as->free_count);
  } else if (const auto* rc = std::get_if<ReclaimState>(&o.payload)) {
    addnum("reclaimed", rc->reclaimed); addnum("event_count", rc->event_count);
  } else if (const auto* cs = std::get_if<CacheState>(&o.payload)) {
    addnum("resident", cs->resident); addnum("evicted", cs->evicted); addnum("evict_count", cs->evict_count);
  } else if (const auto* sys = std::get_if<SystemState>(&o.payload)) {
    addnum("total_physical", sys->total_physical); addnum("total_available", sys->total_available);
    addnum("total_committed", sys->total_committed); addnum("total_paged_pool", sys->total_paged_pool);
  }
  return node;
}

JsonNode build_freshness(const Freshness& f) {
  JsonNode node = JsonNode::make_obj();
  node.obj.emplace_back("age", f.age ? j_int(f.age->nanoseconds()) : j_null());
  node.obj.emplace_back("stale", j_bool(f.stale));
  return node;
}

// The parts of a record that are often not set. One that is absent has its
// default value.
void build_details(const Observation& o, JsonNode& rec) {
  const auto id = [&](const char* k, const auto& v) { if (v) rec.obj.emplace_back(k, j_uint(v->value())); };
  id("object", o.object); id("process", o.process); id("device", o.device); id("worker", o.worker);
  if (o.confidence.valid()) rec.obj.emplace_back("observation_confidence", j_num(o.confidence.score()));
  if (!(o.freshness == Freshness{})) rec.obj.emplace_back("freshness", build_freshness(o.freshness));
  const Provenance& p = o.provenance;
  JsonNode node = JsonNode::make_obj();
  const auto text = [&](const char* k, const std::string& s) { if (!s.empty()) node.obj.emplace_back(k, j_str(s)); };
  if (p.source.valid()) node.obj.emplace_back("source", j_uint(p.source.value()));
  text("source_name", p.source_name); text("provider_version", p.provider_version);
  if (p.machine_id) node.obj.emplace_back("machine_id", j_str(*p.machine_id));
  text("process", p.process); text("runtime_version", p.runtime_version); text("toolchain", p.toolchain);
  text("os", p.os); text("architecture", p.architecture);
  if (p.accelerator) node.obj.emplace_back("accelerator", j_str(*p.accelerator));
  text("driver_version", p.driver_version); text("capture_session", p.capture_session);
  if (p.wall_clock_trusted) node.obj.emplace_back("wall_clock_trusted", j_bool(true));
  if (p.synthetic) node.obj.emplace_back("synthetic", j_bool(true));
  if (!(p.freshness == Freshness{})) node.obj.emplace_back("freshness", build_freshness(p.freshness));
  if (!p.annotations.empty()) node.obj.emplace_back("annotations", j_pairs(p.annotations));
  if (!node.obj.empty()) rec.obj.emplace_back("provenance", std::move(node));
}

JsonNode build_record_obs(const Observation& o) {
  JsonNode rec = JsonNode::make_obj();
  rec.obj.emplace_back("id", j_uint(o.id.value()));
  rec.obj.emplace_back("source", j_uint(o.source.value()));
  rec.obj.emplace_back("mono", j_int(o.timestamp.monotonic.nanoseconds()));
  rec.obj.emplace_back("wall", o.timestamp.wall ? j_int(o.timestamp.wall->nanoseconds()) : j_null());
  rec.obj.emplace_back("seq", j_int(o.timestamp.sequence.value()));
  rec.obj.emplace_back("domain", j_uint(o.domain.value()));
  rec.obj.emplace_back("domain_kind", j_str(to_string(o.domain_kind)));
  rec.obj.emplace_back("generation", j_uint(o.generation.value()));
  rec.obj.emplace_back("epoch", j_uint(o.epoch.value()));
  rec.obj.emplace_back("mech", j_str(to_string(o.provenance.mechanism)));
  rec.obj.emplace_back("confidence", o.provenance.confidence.valid() ? j_num(o.provenance.confidence.score()) : j_null());
  rec.obj.emplace_back("payload", build_payload(o));
  JsonNode ann = JsonNode::make_arr();
  for (const auto& a : o.annotations) {
    JsonNode an = JsonNode::make_obj();
    an.obj.emplace_back("k", j_str(a.key));
    an.obj.emplace_back("v", j_str(a.value));
    ann.arr.push_back(std::move(an));
  }
  rec.obj.emplace_back("annotations", std::move(ann));
  build_details(o, rec);
  return rec;
}

// ---- strict reading --------------------------------------------------------
//
// A member that is absent, or null, is "not given" and leaves its default. A
// member that is given has to have the type the schema names for it: nothing
// malformed is skipped or silently defaulted.

const JsonNode* given(const JsonNode& obj, std::string_view key) {
  for (const auto& kv : obj.obj) {
    if (kv.first == key) {
      return kv.second.kind == JsonNode::K::Null ? nullptr : &kv.second;
    }
  }
  return nullptr;
}

// Exact integer values of a JSON number. A number that is not whole, or is
// outside the target range, is not an integer of that type.
bool json_u64(const JsonNode& n, std::uint64_t& out) {
  if (n.kind != JsonNode::K::Num) return false;
  if (n.integral) {
    if (n.negative && n.magnitude != 0) return false;
    out = n.magnitude;
    return true;
  }
  const double v = n.num;
  if (!(v >= 0.0) || v >= 18446744073709551616.0 || v != std::floor(v)) return false;
  out = static_cast<std::uint64_t>(v);
  return true;
}

bool json_i64(const JsonNode& n, std::int64_t& out) {
  if (n.kind != JsonNode::K::Num) return false;
  constexpr std::uint64_t kLowestMagnitude = 9223372036854775808ull;
  if (n.integral) {
    if (n.negative) {
      if (n.magnitude > kLowestMagnitude) return false;
      out = n.magnitude == kLowestMagnitude
                ? std::numeric_limits<std::int64_t>::min()
                : -static_cast<std::int64_t>(n.magnitude);
    } else {
      if (n.magnitude >= kLowestMagnitude) return false;
      out = static_cast<std::int64_t>(n.magnitude);
    }
    return true;
  }
  const double v = n.num;
  if (!(v >= -9223372036854775808.0) || v >= 9223372036854775808.0 ||
      v != std::floor(v)) {
    return false;
  }
  out = static_cast<std::int64_t>(v);
  return true;
}

ErrorCode first_of(std::initializer_list<ErrorCode> codes) {
  for (const ErrorCode code : codes) {
    if (code != ErrorCode::kNone) return code;
  }
  return ErrorCode::kNone;
}

ErrorCode read_string(const JsonNode& obj, std::string_view key,
                      std::size_t max_bytes, std::string& out,
                      bool* present = nullptr) {
  const JsonNode* v = given(obj, key);
  if (present) *present = v != nullptr;
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Str) return ErrorCode::kMalformedInput;
  if (v->str.size() > max_bytes) return ErrorCode::kBoundExceeded;
  out = v->str;
  return ErrorCode::kNone;
}

ErrorCode read_u64(const JsonNode& obj, std::string_view key, std::uint64_t& out,
                   bool* present = nullptr) {
  const JsonNode* v = given(obj, key);
  if (present) *present = v != nullptr;
  if (!v) return ErrorCode::kNone;
  return json_u64(*v, out) ? ErrorCode::kNone : ErrorCode::kMalformedInput;
}

ErrorCode read_i64(const JsonNode& obj, std::string_view key, std::int64_t& out,
                   bool* present = nullptr) {
  const JsonNode* v = given(obj, key);
  if (present) *present = v != nullptr;
  if (!v) return ErrorCode::kNone;
  return json_i64(*v, out) ? ErrorCode::kNone : ErrorCode::kMalformedInput;
}

ErrorCode read_optional_u64(const JsonNode& obj, std::string_view key,
                            std::optional<std::uint64_t>& out) {
  std::uint64_t value = 0;
  bool present = false;
  const ErrorCode code = read_u64(obj, key, value, &present);
  if (code == ErrorCode::kNone && present) out = value;
  return code;
}

ErrorCode read_optional_double(const JsonNode& obj, std::string_view key,
                               std::optional<double>& out) {
  const JsonNode* v = given(obj, key);
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Num) return ErrorCode::kMalformedInput;
  out = v->num;
  return ErrorCode::kNone;
}

ErrorCode read_bool(const JsonNode& obj, std::string_view key, bool& out) {
  const JsonNode* v = given(obj, key);
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Bool) return ErrorCode::kMalformedInput;
  out = v->b;
  return ErrorCode::kNone;
}

// An enum is written as the name its to_string() gives, so that name is what
// is read back. A name no enumerator has is an invalid enum.
template <typename E>
ErrorCode read_enum(const JsonNode& obj, std::string_view key, E last, E& out) {
  const JsonNode* v = given(obj, key);
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Str) return ErrorCode::kMalformedInput;
  for (std::int32_t i = 0; i <= static_cast<std::int32_t>(last); ++i) {
    const E candidate = static_cast<E>(i);
    if (v->str == to_string(candidate)) {
      out = candidate;
      return ErrorCode::kNone;
    }
  }
  return ErrorCode::kInvalidEnum;
}

template <typename IdType>
ErrorCode read_optional_id(const JsonNode& obj, std::string_view key,
                           std::optional<IdType>& out) {
  std::optional<std::uint64_t> value;
  const ErrorCode code = read_optional_u64(obj, key, value);
  if (code == ErrorCode::kNone && value) out = IdType{*value};
  return code;
}

ErrorCode read_optional_string(const JsonNode& obj, std::string_view key,
                               std::size_t max_bytes, std::optional<std::string>& out) {
  std::string value;
  bool present = false;
  const ErrorCode code = read_string(obj, key, max_bytes, value, &present);
  if (code == ErrorCode::kNone && present) out = std::move(value);
  return code;
}

ErrorCode read_freshness(const JsonNode& obj, Freshness& out) {
  const JsonNode* v = given(obj, "freshness");
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Obj) return ErrorCode::kMalformedInput;
  std::int64_t age = 0;
  bool has_age = false;
  const ErrorCode code = first_of({read_i64(*v, "age", age, &has_age), read_bool(*v, "stale", out.stale)});
  if (code == ErrorCode::kNone && has_age) out.age = Duration{age};
  return code;
}

template <typename List>
ErrorCode read_annotations(const JsonNode& obj, const TraceLimits& limits, List& out) {
  const JsonNode* v = given(obj, "annotations");
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Arr) return ErrorCode::kMalformedInput;
  if (v->arr.size() > limits.max_annotation_count) return ErrorCode::kBoundExceeded;
  for (const auto& a : v->arr) {
    if (a.kind != JsonNode::K::Obj) return ErrorCode::kMalformedInput;
    std::string key, value;
    const ErrorCode code = first_of(
        {read_string(a, "k", limits.max_annotation_bytes, key),
         read_string(a, "v", limits.max_annotation_bytes, value)});
    if (code != ErrorCode::kNone) return code;
    out.push_back({std::move(key), std::move(value)});
  }
  return ErrorCode::kNone;
}

ErrorCode read_details(const JsonNode& node, const TraceLimits& limits, Observation& o) {
  std::optional<double> confidence;
  ErrorCode code = first_of(
      {read_optional_id(node, "object", o.object), read_optional_id(node, "process", o.process),
       read_optional_id(node, "device", o.device), read_optional_id(node, "worker", o.worker),
       read_optional_double(node, "observation_confidence", confidence), read_freshness(node, o.freshness)});
  if (code != ErrorCode::kNone) return code;
  if (confidence && !(*confidence >= 0.0 && *confidence <= 1.0)) return ErrorCode::kMalformedInput;
  if (confidence) o.confidence = Confidence{*confidence};
  const JsonNode* v = given(node, "provenance");
  if (!v) return ErrorCode::kNone;
  if (v->kind != JsonNode::K::Obj) return ErrorCode::kMalformedInput;
  Provenance& p = o.provenance;
  const std::size_t max = limits.max_string_bytes;
  std::uint64_t source = 0;
  code = first_of(
      {read_u64(*v, "source", source), read_string(*v, "source_name", max, p.source_name),
       read_string(*v, "provider_version", max, p.provider_version),
       read_optional_string(*v, "machine_id", max, p.machine_id), read_string(*v, "process", max, p.process),
       read_string(*v, "runtime_version", max, p.runtime_version), read_string(*v, "toolchain", max, p.toolchain),
       read_string(*v, "os", max, p.os), read_string(*v, "architecture", max, p.architecture),
       read_optional_string(*v, "accelerator", max, p.accelerator),
       read_string(*v, "driver_version", max, p.driver_version),
       read_string(*v, "capture_session", max, p.capture_session),
       read_bool(*v, "wall_clock_trusted", p.wall_clock_trusted), read_bool(*v, "synthetic", p.synthetic),
       read_freshness(*v, p.freshness), read_annotations(*v, limits, p.annotations)});
  p.source = SourceId{source};
  return code;
}

// Reads back what build_payload() writes. A field that is absent is unknown.
ErrorCode read_payload(const JsonNode& p, const TraceLimits& limits,
                       ObservationPayload& out) {
  if (p.kind != JsonNode::K::Obj) return ErrorCode::kMalformedInput;
  std::string type = "none";
  ErrorCode code = read_string(p, "type", limits.max_string_bytes, type);
  if (code != ErrorCode::kNone) return code;

  if (type == "none") {
    out = std::monostate{};
    return ErrorCode::kNone;
  }
  if (type == "metric") {
    std::string mtype;
    MemoryKind kind = MemoryKind::kUnknown;
    code = first_of({read_string(p, "mtype", limits.max_string_bytes, mtype),
                     read_enum(p, "kind", MemoryKind::kOther, kind)});
    if (code != ErrorCode::kNone) return code;
    if (mtype == "gauge") {
      GaugeSample g{};
      g.kind = kind;
      code = read_optional_double(p, "value", g.value);
      if (code != ErrorCode::kNone) return code;
      out = MetricSample{g};
      return ErrorCode::kNone;
    }
    if (mtype == "counter") {
      CounterSample c{};
      c.kind = kind;
      code = first_of({read_optional_u64(p, "value", c.value),
                       read_bool(p, "reset", c.reset)});
      if (code != ErrorCode::kNone) return code;
      out = MetricSample{c};
      return ErrorCode::kNone;
    }
    if (mtype == "distribution") {
      DistributionSample d{};
      d.kind = kind;
      DistributionSummary& s = d.summary;
      code = first_of({read_optional_double(p, "mean", s.mean),
                       read_optional_double(p, "min", s.min),
                       read_optional_double(p, "max", s.max),
                       read_optional_double(p, "p50", s.p50),
                       read_optional_double(p, "p90", s.p90),
                       read_optional_double(p, "p95", s.p95),
                       read_optional_double(p, "p99", s.p99),
                       read_optional_u64(p, "count", s.count)});
      if (code != ErrorCode::kNone) return code;
      out = MetricSample{d};
      return ErrorCode::kNone;
    }
    return ErrorCode::kInvalidEnum;
  }
  if (type == "event") {
    Event ev;
    std::string message;
    bool has_message = false;
    code = first_of(
        {read_enum(p, "etype", EventType::kOther, ev.type),
         read_enum(p, "severity", EventSeverity::kCritical, ev.severity),
         read_enum(p, "esource", EventSource::kSystem, ev.source),
         read_string(p, "message", limits.max_string_bytes, message, &has_message),
         read_annotations(p, limits, ev.annotations)});
    if (code != ErrorCode::kNone) return code;
    if (has_message) ev.message = std::move(message);
    out = std::move(ev);
    return ErrorCode::kNone;
  }
  if (type == "domain_state") {
    DomainState ds;
    std::uint64_t domain = 0;
    DomainCapacity& cap = ds.capacity;
    code = first_of({read_u64(p, "domain", domain),
                     read_optional_u64(p, "physical", cap.physical),
                     read_optional_u64(p, "governed", cap.governed),
                     read_optional_u64(p, "committed", cap.committed),
                     read_optional_u64(p, "reserved", cap.reserved),
                     read_optional_u64(p, "allocated", cap.allocated),
                     read_optional_u64(p, "live", cap.live),
                     read_optional_u64(p, "available", cap.available),
                     read_optional_u64(p, "cached", cap.cached),
                     read_optional_u64(p, "pinned", cap.pinned),
                     read_optional_u64(p, "mapped", cap.mapped)});
    if (code != ErrorCode::kNone) return code;
    ds.domain = DomainId{domain};
    out = ds;
    return ErrorCode::kNone;
  }
  if (type == "pressure_state") {
    PressureState ps;
    code = first_of({read_optional_double(p, "level", ps.level),
                     read_optional_u64(p, "available", ps.available)});
    if (code != ErrorCode::kNone) return code;
    out = ps;
    return ErrorCode::kNone;
  }
  const auto num = [&](const char* key, std::optional<std::uint64_t>& v) { return read_optional_u64(p, key, v); };
  if (type == "object_state") {
    ObjectState s;
    std::uint64_t object = 0;
    code = first_of({read_u64(p, "object", object), read_enum(p, "kind", MemoryKind::kOther, s.kind), num("size", s.size), num("resident", s.resident)});
    s.object = ObjectId{object};
    out = s;
    return code;
  }
  if (type == "residency_state") {
    ResidencyState s;
    code = first_of({num("resident", s.resident), num("total", s.total)});
    out = s;
    return code;
  }
  if (type == "transfer_state") {
    TransferState s;
    std::int64_t duration = 0;
    bool has_duration = false;
    code = first_of({num("moved", s.moved), read_i64(p, "duration", duration, &has_duration)});
    if (code == ErrorCode::kNone && duration < 0) return ErrorCode::kInvalidTimestamp;
    if (has_duration) s.duration = Duration{duration};
    out = s;
    return code;
  }
  if (type == "allocation_state") {
    AllocationState s;
    code = first_of({num("allocated", s.allocated), num("freed", s.freed), num("alloc_count", s.alloc_count), num("free_count", s.free_count)});
    out = s;
    return code;
  }
  if (type == "reclaim_state") {
    ReclaimState s;
    code = first_of({num("reclaimed", s.reclaimed), num("event_count", s.event_count)});
    out = s;
    return code;
  }
  if (type == "cache_state") {
    CacheState s;
    code = first_of({num("resident", s.resident), num("evicted", s.evicted), num("evict_count", s.evict_count)});
    out = s;
    return code;
  }
  if (type == "system_state") {
    SystemState s;
    code = first_of({num("total_physical", s.total_physical), num("total_available", s.total_available),
                     num("total_committed", s.total_committed), num("total_paged_pool", s.total_paged_pool)});
    out = s;
    return code;
  }
  return ErrorCode::kInvalidEnum;
}

ErrorCode read_record(const JsonNode& node, const TraceLimits& limits,
                      Observation& o) {
  if (node.kind != JsonNode::K::Obj) return ErrorCode::kMalformedInput;
  std::uint64_t id = 0, source = 0, domain = 0, generation = 0, epoch = 0;
  std::int64_t mono = 0, wall = 0, seq = 0;
  bool has_wall = false;
  std::optional<double> confidence;
  ErrorCode code = first_of(
      {read_u64(node, "id", id), read_u64(node, "source", source),
       read_i64(node, "mono", mono), read_i64(node, "wall", wall, &has_wall),
       read_i64(node, "seq", seq), read_u64(node, "domain", domain),
       read_enum(node, "domain_kind", DomainKind::kUserDefined, o.domain_kind),
       read_u64(node, "generation", generation), read_u64(node, "epoch", epoch),
       read_enum(node, "mech", ObservationMechanism::kExternal,
                 o.provenance.mechanism),
       read_optional_double(node, "confidence", confidence),
       read_annotations(node, limits, o.annotations)});
  if (code != ErrorCode::kNone) return code;
  if (mono < 0) return ErrorCode::kInvalidTimestamp;
  if (confidence && !(*confidence >= 0.0 && *confidence <= 1.0)) {
    return ErrorCode::kMalformedInput;
  }
  o.id = ObservationId{id};
  o.source = SourceId{source};
  o.timestamp.monotonic = MonotonicTimestamp{mono};
  if (has_wall) o.timestamp.wall = WallTimestamp{wall};
  o.timestamp.sequence = SequenceNo{seq};
  o.domain = DomainId{domain};
  o.generation = Generation{generation};
  o.epoch = Epoch{epoch};
  if (confidence) o.provenance.confidence = Confidence{*confidence};
  if (const JsonNode* p = given(node, "payload")) {
    code = read_payload(*p, limits, o.payload);
    if (code != ErrorCode::kNone) return code;
  }
  return read_details(node, limits, o);
}

}  // namespace

Result<std::string> serialize_trace_json(const Trace& trace) {
  if (const Error e = check_writable(trace); !e.ok()) return Result<std::string>{e};
  JsonNode root = JsonNode::make_obj();
  root.obj.emplace_back("magic", j_str(trace.format));
  root.obj.emplace_back("version", j_int(trace.version));
  root.obj.emplace_back("session", j_uint(trace.session.value()));
  root.obj.emplace_back("id", j_uint(trace.id.value()));
  root.obj.emplace_back("capture_machine", j_str(trace.capture_machine));
  root.obj.emplace_back("capture_toolchain", j_str(trace.capture_toolchain));
  root.obj.emplace_back("capture_os", j_str(trace.capture_os));
  root.obj.emplace_back("capture_arch", j_str(trace.capture_arch));
  root.obj.emplace_back("capture_mechanism", j_str(trace.capture_mechanism));
  JsonNode ann = JsonNode::make_arr();
  for (const auto& a : trace.annotations) {
    JsonNode an = JsonNode::make_obj();
    an.obj.emplace_back("k", j_str(a.key));
    an.obj.emplace_back("v", j_str(a.value));
    ann.arr.push_back(std::move(an));
  }
  root.obj.emplace_back("annotations", std::move(ann));
  JsonNode recs = JsonNode::make_arr();
  for (const auto& r : trace.records) {
    recs.arr.push_back(build_record_obs(r.observation));
  }
  root.obj.emplace_back("records", std::move(recs));
  std::ostringstream os;
  os.imbue(std::locale::classic());
  emit(root, os);
  return ok(os.str());
}

Result<Trace> deserialize_trace_json(std::string_view text, const TraceLimits& asked) {
  const TraceLimits limits = tightened(asked);
  JsonParser parser(text);
  auto root_res = parser.parse();
  if (!root_res.ok()) {
    return Result<Trace>{root_res.error()};
  }
  const JsonNode& root = root_res.value();
  if (root.kind != JsonNode::K::Obj) {
    return fail<Trace>(ErrorCode::kMalformedInput, "trace root must be an object");
  }

  // The version names the schema everything else is read by, so it is required.
  std::uint64_t version = 0;
  bool has_version = false;
  if (read_u64(root, "version", version, &has_version) != ErrorCode::kNone ||
      !has_version) {
    return fail<Trace>(ErrorCode::kMalformedInput,
                       "trace version missing or not an integer");
  }
  if (version != kTraceFormatVersion) {
    return fail<Trace>(ErrorCode::kUnsupportedVersion, "unsupported version");
  }

  Trace trace;
  trace.version = kTraceFormatVersion;
  std::uint64_t session = 0, id = 0;
  const std::size_t max_string = limits.max_string_bytes;
  const ErrorCode header = first_of(
      {read_string(root, "magic", max_string, trace.format),
       read_u64(root, "session", session), read_u64(root, "id", id),
       read_string(root, "capture_machine", max_string, trace.capture_machine),
       read_string(root, "capture_toolchain", max_string, trace.capture_toolchain),
       read_string(root, "capture_os", max_string, trace.capture_os),
       read_string(root, "capture_arch", max_string, trace.capture_arch),
       read_string(root, "capture_mechanism", max_string, trace.capture_mechanism),
       read_annotations(root, limits, trace.annotations)});
  if (header != ErrorCode::kNone) {
    return fail<Trace>(header, "bad trace header field");
  }
  trace.session = SessionId{session};
  trace.id = TraceId{id};

  if (const JsonNode* recs = given(root, "records")) {
    if (recs->kind != JsonNode::K::Arr) {
      return fail<Trace>(ErrorCode::kMalformedInput, "records must be an array");
    }
    if (recs->arr.size() > limits.max_records) {
      return fail<Trace>(ErrorCode::kBoundExceeded, "record count bound");
    }
    trace.records.reserve(recs->arr.size());
    for (const auto& rnode : recs->arr) {
      TraceRecord rec;
      const ErrorCode code = read_record(rnode, limits, rec.observation);
      if (code != ErrorCode::kNone) {
        return fail<Trace>(code, "bad trace record");
      }
      trace.records.push_back(std::move(rec));
    }
  }
  return ok(std::move(trace));
}

}  // namespace memory_observatory
