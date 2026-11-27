// SPDX-License-Identifier: MPL-2.0
#include "index.hpp"
#include "api/status_boundary.hpp"
#include "clock.hpp"
#include "duration.hpp"
#include "latm.hpp"
#include "reservation_allocator.hpp"
#include <algorithm>
#include <cstring>
#include <tuple>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}
#endif
namespace kirino::mmt {
namespace {
using SteadyClock = std::chrono::steady_clock;

struct Failure {
  KirinoStatus status;
  KirinoResumeReason reason;
};

[[noreturn]] void fail(KirinoStatus status, KirinoResumeReason reason) {
  throw Failure{status, reason};
}

struct Operation {
  KirinoResumeReport &report;
  InputReader &reader;
  SteadyClock::time_point deadline;
  uint64_t maximum;

  void check() const {
    if (reader.interrupted())
      fail(reader.status(), reader.status() == KIRINO_CANCELLED            ? KIRINO_RESUME_CANCELLED
                            : reader.status() == KIRINO_SOURCE_CHANGED     ? KIRINO_RESUME_CHANGED
                            : reader.limit_reason() == ReadLimit::deadline ? KIRINO_RESUME_DEADLINE
                                                                           : KIRINO_RESUME_LIMIT);
    if (SteadyClock::now() >= deadline)
      fail(KIRINO_LIMIT, KIRINO_RESUME_DEADLINE);
  }

  void consume(size_t bytes) {
    check();
    if (bytes > maximum - report.parse_bytes)
      fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
    report.parse_bytes += bytes;
  }
};

bool scope(const Witness &a, const Witness &b) {
  return a.header.track.value == b.header.track.value && a.header.epoch == b.header.epoch &&
         a.header.observation.acquisition_epoch == b.header.observation.acquisition_epoch &&
         a.header.configuration_revision == b.header.configuration_revision;
}

bool same_source_receipts(const std::optional<SourceTiming> &expected,
                          const std::optional<SourceTiming> &actual) {
  if (!expected || !actual)
    return false;
  const auto receipt = [](const SourceTiming &v) {
    return std::tie(v.ntp, v.pts_offset, v.dts_offset, v.timescale, v.access_unit_index,
                    v.leap_indicator, v.applied_leap_correction, v.timestamp_receipt,
                    v.extended_timestamp_receipt, v.sample_number, v.index_from_sample_number,
                    v.mpu_head, v.ordinal_qualified);
  };
  return receipt(*expected) == receipt(*actual);
}

// Both providers hash the same bounded chunks used by the resume verifier.
class WitnessSHA256 {
#ifdef __APPLE__
  CC_SHA256_CTX context_;

public:
  WitnessSHA256() { CC_SHA256_Init(&context_); }

  void update(const uint8_t *data, uint32_t size) { CC_SHA256_Update(&context_, data, size); }

  void finish(uint8_t *out) { CC_SHA256_Final(out, &context_); }
#else
  std::unique_ptr<AVSHA, decltype(&av_free)> context_{av_sha_alloc(), av_free};

public:
  WitnessSHA256() {
    if (!context_ || av_sha_size > 256)
      throw api::Error{KIRINO_NO_MEMORY};
    av_sha_init(context_.get(), 256);
  }

  void update(const uint8_t *data, uint32_t size) { av_sha_update(context_.get(), data, size); }

  void finish(uint8_t *out) { av_sha_final(context_.get(), out); }
#endif
};

std::array<uint8_t, 32> digest(const Sample &sample, Operation *operation = nullptr) {
  WitnessSHA256 sha;
  const auto hash = [&](std::span<const uint8_t> bytes) {
    for (size_t begin = 0; begin < bytes.size();) {
      const auto count = std::min<size_t>(4096, bytes.size() - begin);
      if (operation)
        operation->consume(count);
      sha.update(bytes.data() + begin, static_cast<uint32_t>(count));
      begin += count;
    }
  };
  hash(sample.payload);
  for (const auto &resource : sample.resources) {
    const std::array<uint8_t, 2> key{resource.subsample_number, resource.data_type};
    hash(key);
    const uint64_t size = resource.bytes.size();
    hash({reinterpret_cast<const uint8_t *>(&size), sizeof(size)});
    hash(resource.bytes);
  }
  std::array<uint8_t, 32> out{};
  sha.finish(out.data());
  return out;
}

bool authority(const Witness &w, const Parser &parser) {
  const auto selected = parser.selection_info();
  const auto root = parser.information();
  if (!root || !root->inventory || selected.acquisition.state != KIRINO_ACQUISITION_AVAILABLE ||
      selected.selected_service.value != w.configuration->data.description.service.value ||
      selected.observation.acquisition_epoch != w.header.observation.acquisition_epoch ||
      parser.native_epoch() != w.header.epoch)
    return false;
  const auto track = std::find_if(
      root->inventory->tracks.begin(), root->inventory->tracks.end(), [&](const auto &c) {
        return c->data.description.track.value == w.header.track.value &&
               c->data.description.revision == w.header.configuration_revision &&
               TrackConfiguration::equivalent(c->data, w.configuration->data);
      });
  if (track == root->inventory->tracks.end())
    return false;
  for (const auto &mpt : root->mpt_evidence)
    if (mpt->service == w.configuration->data.transport.service &&
        mpt->route_generation == w.route_generation &&
        mpt->id.value == w.configuration->data.description.service.value)
      return true;
  return false;
}

uint64_t bounded(uint64_t requested, uint64_t ceiling) {
  return requested ? std::min(requested, ceiling) : ceiling;
}
} // namespace

std::array<uint8_t, 32> RawWitnessHash::value() const {
  WitnessSHA256 sha;
  sha.update(chain.data(), chain.size());
  std::array<uint8_t, 8> length{};
  for (unsigned i = 0; i < length.size(); ++i)
    length[i] = uint8_t(pending >> (i * 8));
  sha.update(length.data(), length.size());
  sha.update(block.data(), static_cast<uint32_t>(pending));
  std::array<uint8_t, 32> out{};
  sha.finish(out.data());
  return out;
}

void RawWitnessHash::update(std::span<const uint8_t> bytes) {
  while (!bytes.empty()) {
    const auto count = std::min(block.size() - pending, bytes.size());
    std::memcpy(block.data() + pending, bytes.data(), count);
    pending += count;
    end += count;
    bytes = bytes.subspan(count);
    if (pending == block.size()) {
      chain = value();
      pending = 0;
    }
  }
}

void Index::observe_raw(std::span<const uint8_t> bytes, uint64_t offset,
                        const Parser &parser) noexcept {
  try {
    auto scratch = budget_.reserve(StorageKind::index, 1024);
    if (source_head_) {
      if (offset != raw_.end)
        source_head_ = false;
      else
        raw_.update(bytes);
    }
    const auto receipt = parser.restart_receipt(parser.selection_info().selected_service);
    const auto advance = [&](RawWitnessHash &hash, bool &valid) {
      if (!valid)
        return;
      if (hash.end < offset || hash.end > offset + bytes.size())
        valid = false;
      else
        hash.update(bytes.subspan(size_t(hash.end - offset)));
    };
    advance(previous_restart_raw_, previous_restart_valid_);
    if (receipt && receipt->header_begin >= offset &&
        receipt->header_begin < offset + bytes.size() &&
        (!restart_hash_valid_ || receipt->header_begin > restart_begin_)) {
      advance(restart_raw_, restart_hash_valid_);
      previous_restart_raw_ = restart_raw_;
      previous_restart_begin_ = restart_begin_;
      previous_restart_valid_ = restart_hash_valid_;
      restart_begin_ = receipt->header_begin;
      restart_raw_ = {};
      restart_raw_.end = restart_begin_;
      restart_hash_valid_ = true;
    }
    advance(restart_raw_, restart_hash_valid_);
  } catch (...) {
    source_head_ = restart_hash_valid_ = previous_restart_valid_ = false;
    complete_ = false;
  }
}

void Index::thin() {
  complete_ = false;
  if (bucket_ > UINT64_MAX / 2)
    return;
  bucket_ *= 2;
  std::array<size_t, 64> first{}, last{};
  size_t groups = 0;
  for (size_t i = 0; i < entries_.size(); ++i) {
    size_t group = 0;
    while (group < groups && !scope(entries_[i], entries_[first[group]]))
      ++group;
    if (group == groups) {
      first[groups] = i;
      ++groups;
    }
    last[group] = i;
  }
  size_t output = 0;
  for (size_t i = 0; i < entries_.size(); ++i) {
    const auto endpoint = [&](const auto &indices) {
      return std::find(indices.begin(), indices.begin() + groups, i) != indices.begin() + groups;
    };
    if (endpoint(first) || endpoint(last) || entries_[i].header.decode_order % bucket_ == 0) {
      if (output != i)
        entries_[output] = std::move(entries_[i]);
      ++output;
    }
  }
  entries_.resize(output);
}

void Index::observe(const Sample &s, const Parser &parser) noexcept {
  try {
    if (observed_ == UINT64_MAX) {
      complete_ = false;
      return;
    }
    ++observed_;
    if (!s.header.input_range || !s.header.source_timing || !s.header.pts.valid ||
        !s.header.parse_dependency_end) {
      complete_ = false;
      return;
    }
    const auto &h = s.header;
    for (const auto &e : entries_)
      if (e.header.track.value == h.track.value &&
          e.header.observation.acquisition_epoch == h.observation.acquisition_epoch &&
          e.header.input_range == h.input_range &&
          same_source_receipts(e.header.source_timing, h.source_timing) &&
          e.header.configuration_revision == h.configuration_revision)
        return;
    auto scratch = budget_.reserve(StorageKind::index, 1024);
    if (!entries_owner_) {
      const auto capacity =
          std::min({size_t(65536), budget_.limits().index.objects,
                    budget_.available_bytes(StorageKind::index) / (2 * sizeof(Witness))});
      if (capacity < 2) {
        complete_ = false;
        return;
      }
      auto entries_owner = budget_.reserve(StorageKind::index, capacity * sizeof(Witness) + 256);
      entries_.reserve(capacity);
      entries_owner_ = std::move(entries_owner);
    }
    Witness w{};
    w.header = h;
    if (source_head_) {
      w.raw_end = raw_.end;
      w.raw_digest = raw_.value();
    }
    const auto dependencies_begin =
        std::min({h.input_range->begin, h.source_timing->timestamp_receipt.range.begin,
                  h.source_timing->extended_timestamp_receipt.range.begin});
    const auto receipt =
        parser.restart_receipt(s.configuration->data.description.service, dependencies_begin);
    if (receipt && receipt->mpt_range.end <= h.input_range->begin)
      w.bootstrap_begin = receipt->header_begin;
    const auto use_restart = [&](const RawWitnessHash &hash, uint64_t begin, bool valid) {
      if (valid && w.bootstrap_begin && begin <= *w.bootstrap_begin) {
        w.raw_begin = begin;
        w.raw_end = hash.end;
        w.raw_digest = hash.value();
      }
    };
    use_restart(previous_restart_raw_, previous_restart_begin_, previous_restart_valid_);
    use_restart(restart_raw_, restart_begin_, restart_hash_valid_);
    std::array<size_t, 64> group_first{};
    size_t scopes = 0;
    bool same_scope = false;
    for (size_t i = 0; i < entries_.size(); ++i) {
      size_t group = 0;
      while (group < scopes && !scope(entries_[i], entries_[group_first[group]]))
        ++group;
      if (group == scopes)
        group_first[scopes++] = i;
      same_scope |=
          entries_[i].header.track.value == h.track.value && entries_[i].header.epoch == h.epoch &&
          entries_[i].header.configuration_revision == h.configuration_revision &&
          entries_[i].header.observation.acquisition_epoch == h.observation.acquisition_epoch;
      if (entries_[i].header.track.value == h.track.value &&
          entries_[i].header.configuration_revision == h.configuration_revision)
        w.configuration = entries_[i].configuration;
    }
    if (!same_scope && scopes == group_first.size()) {
      complete_ = false;
      return;
    }
    if (!w.configuration) {
      if (s.configuration->copy_for_index(budget_, w.configuration) != KIRINO_OK) {
        complete_ = false;
        return;
      }
    }
    const auto root = parser.information();
    if (!root) {
      complete_ = false;
      return;
    }
    for (const auto &mpt : root->mpt_evidence)
      if (mpt->service == w.configuration->data.transport.service) {
        w.mpt_range = mpt->input_range;
        w.route_generation = mpt->route_generation;
      }
    if (receipt) {
      w.mpt_range = receipt->mpt_range;
      w.route_generation = receipt->route_generation;
    }
    for (const auto &flow : root->flows)
      if (flow->context == w.configuration->data.transport.service.context) {
        w.flow = flow->flow;
        w.has_flow = true;
      }
    if (w.mpt_range.begin >= w.mpt_range.end) {
      complete_ = false;
      return;
    }
    w.digest = digest(s);
    w.payload_bytes = s.payload.size();
    w.resource_count = s.resources.size();
    for (const auto &r : s.resources)
      w.resource_bytes += r.bytes.size();
    while (entries_.size() == entries_.capacity()) {
      const auto size = entries_.size();
      thin();
      if (size == entries_.size()) {
        size_t first = entries_.size(), latest = entries_.size();
        for (size_t i = 0; i < entries_.size(); ++i)
          if (scope(entries_[i], w)) {
            if (first == entries_.size())
              first = i;
            latest = i;
          }
        if (latest == first) {
          complete_ = false;
          return;
        }
        entries_.erase(entries_.begin() + latest);
      }
    }
    entries_.push_back(std::move(w));
  } catch (...) {
    complete_ = false;
  }
}

bool Index::current(const Parser &parser) const noexcept {
  if (!current_ || current_->raw.empty())
    return false;
  const auto root = parser.information();
  if (!root || !root->inventory)
    return false;
  for (const auto &track : root->inventory->tracks) {
    if (track->data.description.service.value != current_->view.service.value)
      continue;
    if (std::none_of(current_->witnesses.begin(), current_->witnesses.end(), [&](const auto &w) {
          return w.configuration->data.transport == track->data.transport &&
                 TrackConfiguration::equivalent(w.configuration->data, track->data);
        }))
      return false;
  }
  return std::all_of(current_->witnesses.begin(), current_->witnesses.end(),
                     [&](const auto &w) { return authority(w, parser); });
}

KirinoStatus Index::resolve(const KirinoResumeRequest &request, KirinoInput &input,
                            KirinoSourceIdentity &identity, const Parser &primary,
                            std::shared_ptr<const ResumeProof> &out,
                            KirinoResumeReport &report) noexcept {
  out.reset();
  report = {};
  report.index_entries = entries_.size();
  report.index_coverage_complete = complete_;
  if (busy_) {
    report.reason = KIRINO_RESUME_BUSY;
    return KIRINO_AGAIN;
  }
  busy_ = true;

  struct End {
    bool &busy;

    ~End() { busy = false; }
  } end{busy_};

  try {
    auto *physical = input.reader.physical_owner();
    if (!physical)
      fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
    kirino_input_retain(&input);
    std::unique_ptr<KirinoInput, decltype(&kirino_input_release)> input_owner(&input,
                                                                              kirino_input_release);
    Operation operation{report, *physical,
                        SteadyClock::now() +
                            std::chrono::milliseconds(bounded(request.max_milliseconds, 2000)),
                        bounded(request.max_parse_bytes, 96 * 1024 * 1024)};
    operation.check();
    const Witness *chosen = nullptr;
    for (const auto &w : entries_) {
      operation.check();
      if (!authority(w, primary) || !w.header.random_access ||
          (request.track.value && request.track.value != w.header.track.value))
        continue;
      if (request.target.valid) {
        if (request.target.epoch != w.header.epoch || request.target.timescale <= 0)
          continue;
        const auto order = compare({0, w.header.pts.value, uint32_t(w.header.pts.timescale)},
                                   {0, request.target.value, uint32_t(request.target.timescale)});
        if (!order || *order > 0)
          continue;
      }
      if (!chosen || w.header.input_range->begin > chosen->header.input_range->begin)
        chosen = &w;
    }
    if (!chosen)
      fail(KIRINO_AGAIN, KIRINO_RESUME_NO_INDEX);
    const auto &s = *chosen->header.source_timing;
    if (!s.ordinal_qualified || !s.mpu_head || !s.timescale ||
        s.timestamp_receipt.range.begin >= s.timestamp_receipt.range.end ||
        s.extended_timestamp_receipt.range.begin >= s.extended_timestamp_receipt.range.end)
      fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
    const size_t maximum_witnesses = bounded(request.max_witnesses, 64);
    const auto metadata_maximum = bounded(request.max_metadata_bytes, 2 * 1024 * 1024);
    const size_t metadata_bytes = sizeof(ResumeProof) + 16384 + maximum_witnesses * sizeof(Witness);
    if (metadata_bytes > metadata_maximum)
      fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
    operation.check();
    auto metadata = budget_.reserve(StorageKind::index, metadata_bytes);
    std::vector<Witness> expected;
    expected.reserve(maximum_witnesses);
    // The primary parser withdraws its information once cancelled or failed,
    // which can happen between the authority checks above and here.
    const auto root = primary.information();
    if (!root || !root->inventory)
      fail(KIRINO_CANCELLED, KIRINO_RESUME_CANCELLED);
    uint64_t parse_end = *chosen->header.parse_dependency_end, raw_begin = chosen->raw_begin,
             raw_end = chosen->raw_end;
    const auto add = [&](const Witness &w) {
      operation.check();
      if (std::any_of(expected.begin(), expected.end(), [&](const auto &old) {
            return old.header.track.value == w.header.track.value &&
                   old.header.input_range == w.header.input_range;
          }))
        return;
      if (expected.size() == maximum_witnesses)
        fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
      expected.push_back(w);
      parse_end = std::max(parse_end, *w.header.parse_dependency_end);
      raw_end = std::max(raw_end, w.raw_end);
      raw_begin = std::min(raw_begin, w.raw_begin);
    };
    add(*chosen);
    for (const auto &track : root->inventory->tracks) {
      if (track->data.description.service.value !=
          chosen->configuration->data.description.service.value)
        continue;
      const Witness *component = nullptr;
      for (const auto &w : entries_)
        if (w.header.track.value == track->data.description.track.value && authority(w, primary) &&
            (track->data.description.kind != KIRINO_MEDIA_VIDEO || w.header.random_access) &&
            (track->data.description.kind == KIRINO_MEDIA_AUDIO ||
             w.header.input_range->begin <= chosen->header.input_range->begin) &&
            (!component || w.header.input_range->begin > component->header.input_range->begin))
          component = &w;
      if (!component)
        fail(KIRINO_AGAIN, track->data.description.kind == KIRINO_MEDIA_CAPTION
                               ? KIRINO_RESUME_SUBTITLE_STATE
                               : KIRINO_RESUME_BOOTSTRAP);
      add(*component);
    }
    for (const auto &w : entries_)
      if (scope(w, *chosen) && w.header.input_range->begin > chosen->header.input_range->begin) {
        if (expected.size() == maximum_witnesses)
          break;
        add(w);
      }
    const auto raw_maximum = std::min<uint64_t>(bounded(request.max_raw_bytes, 32 * 1024 * 1024),
                                                budget_.limits().raw.bytes);
    if (!raw_end || raw_end < parse_end || raw_begin >= raw_end || raw_begin > INT64_MAX)
      fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
    if (raw_end - raw_begin > raw_maximum || raw_end - raw_begin > SIZE_MAX)
      fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
    operation.check();
    auto raw_owner = budget_.reserve(StorageKind::raw, size_t(raw_end - raw_begin) + 256);
    std::vector<uint8_t> raw(size_t(raw_end - raw_begin), uint8_t{});
    auto &reader = *physical;
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                               operation.deadline - SteadyClock::now())
                               .count();
    if (remaining <= 0)
      fail(KIRINO_LIMIT, KIRINO_RESUME_DEADLINE);
    reader.begin(bounded(request.max_read_bytes, 64 * 1024 * 1024), bounded(request.max_reads, 256),
                 uint32_t(remaining));

    struct Stop {
      InputReader &r;

      ~Stop() { r.end(); }
    } stop{reader};

    const auto seek = input.seek(int64_t(raw_begin), KIRINO_SEEK_SET);
    operation.check();
    if (seek.status != KIRINO_OK)
      fail(seek.status, seek.status == KIRINO_UNSUPPORTED || seek.status == KIRINO_END
                            ? KIRINO_RESUME_BOOTSTRAP
                            : KIRINO_RESUME_IO);
    if (uint64_t(seek.actual_offset) != raw_begin)
      fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
    size_t received = 0;
    while (received < raw.size()) {
      operation.check();
      const auto result =
          input.read(raw.data() + received, std::min<size_t>(256 * 1024, raw.size() - received));
      report.reads = reader.read_count();
      report.read_bytes = reader.byte_count();
      operation.check();
      if (result.status != KIRINO_OK)
        fail(result.status, reader.limit_reason() == ReadLimit::deadline ? KIRINO_RESUME_DEADLINE
                            : result.status == KIRINO_CANCELLED          ? KIRINO_RESUME_CANCELLED
                            : result.status == KIRINO_LIMIT              ? KIRINO_RESUME_LIMIT
                                                                         : KIRINO_RESUME_IO);
      if (result.physical_offset != raw_begin + received)
        fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
      received += result.count;
    }
    report.raw_begin = raw_begin;
    report.raw_end = raw_end;
    uint64_t bootstrap_end = 0;
    for (const auto &w : expected) {
      if (!w.bootstrap_begin || *w.bootstrap_begin < raw_begin || *w.bootstrap_begin > raw_end ||
          raw_end - *w.bootstrap_begin < 4)
        fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
      const auto at = size_t(*w.bootstrap_begin - raw_begin);
      operation.consume(4);
      if (raw[at] != 0x7f || raw[at + 1] < 1 || raw[at + 1] > 3)
        fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
      const uint64_t end = *w.bootstrap_begin + 4 + (uint16_t(raw[at + 2]) << 8 | raw[at + 3]);
      if (end > raw_end || end > w.mpt_range.end)
        fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
      bootstrap_end = std::max(bootstrap_end, end);
    }
    std::array<size_t, 64> order{};
    for (size_t i = 0; i < expected.size(); ++i)
      order[i] = i;
    std::sort(order.begin(), order.begin() + expected.size(), [&](size_t a, size_t b) {
      return std::tie(expected[a].raw_begin, expected[a].raw_end) <
             std::tie(expected[b].raw_begin, expected[b].raw_end);
    });
    RawWitnessHash raw_hash;
    uint64_t hash_begin = UINT64_MAX;
    for (size_t j = 0; j < expected.size(); ++j) {
      const auto &w = expected[order[j]];
      if (w.raw_begin != hash_begin) {
        raw_hash = {};
        raw_hash.end = hash_begin = w.raw_begin;
      }
      if (w.raw_begin < raw_begin || w.raw_end < *w.header.parse_dependency_end ||
          w.raw_end > raw_end)
        fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
      while (raw_hash.end < w.raw_end) {
        const auto count = std::min<uint64_t>(4096, w.raw_end - raw_hash.end);
        operation.consume(count);
        raw_hash.update(std::span(raw).subspan(size_t(raw_hash.end - raw_begin), size_t(count)));
      }
      operation.consume(1024);
      if (raw_hash.value() != w.raw_digest)
        fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
    }
    KirinoObservationID acquired{};
    const auto acquisition = next_acquisition(identity, acquired);
    if (acquisition != KIRINO_OK)
      throw api::Error{acquisition};
    Parser replay(
        acquired, identity.catalog, acquired.acquisition_epoch, budget_, Collection::playback,
        selection::Intent{selection::Canonical{chosen->configuration->data.description.service}});
    std::array<bool, 64> matched{};
    std::array<KirinoTime, 64> replay_pts{};
    std::array<KirinoTime, 64> terminal_durations{};
    std::vector<std::shared_ptr<const HEVCHeaderReferences>> headers;
    headers.reserve(maximum_witnesses);
    size_t retained_header_bytes = 0;
    std::shared_ptr<const Sample> first;
    const auto drain = [&] {
      for (;;) {
        operation.check();
        std::shared_ptr<const Sample> actual;
        const auto status = replay.next(actual);
        if (status == KIRINO_AGAIN || status == KIRINO_END)
          break;
        if (status != KIRINO_OK)
          fail(status, KIRINO_RESUME_BOOTSTRAP);
        for (size_t i = 0; i < expected.size(); ++i) {
          const auto &w = expected[i];
          if (w.configuration->data.transport != actual->configuration->data.transport ||
              w.header.input_range != actual->header.input_range)
            continue;
          if (matched[i])
            fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
          if (!TrackConfiguration::equivalent(w.configuration->data, actual->configuration->data) ||
              !same_source_receipts(w.header.source_timing, actual->header.source_timing) ||
              w.header.mpu_sequence_number != actual->header.mpu_sequence_number ||
              w.header.parse_dependency_end != actual->header.parse_dependency_end ||
              actual->header.corrupt || w.header.random_access != actual->header.random_access ||
              w.payload_bytes != actual->payload.size() ||
              w.resource_count != actual->resources.size() ||
              digest(*actual, &operation) != w.digest)
            fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
          const auto replay_root = replay.information();
          if (!replay_root)
            fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
          bool flow = !w.has_flow;
          for (const auto &e : replay_root->flows)
            if (e->context == w.configuration->data.transport.service.context && e->flow == w.flow)
              flow = true;
          const auto &timing = *actual->header.source_timing;
          const auto receipt = replay.restart_receipt(
              actual->configuration->data.description.service,
              std::min({actual->header.input_range->begin, timing.timestamp_receipt.range.begin,
                        timing.extended_timestamp_receipt.range.begin}));
          if (!flow || !receipt || receipt->header_begin != w.bootstrap_begin ||
              receipt->mpt_range != w.mpt_range)
            fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
          const auto kind = w.configuration->data.description.kind;
          InitializationWork work{};
          work.deadline = operation.deadline;
          work.is_cancelled = [](const void *p) {
            return static_cast<const InputReader *>(p)->status() == KIRINO_CANCELLED;
          };
          work.cancel_context = physical;
          work.max_scan_bytes = size_t(operation.maximum - report.parse_bytes);
          size_t consumed = 0;
          work.consumed_scan_bytes = &consumed;
          const auto transaction_bytes = metadata_bytes + retained_header_bytes;
          if (transaction_bytes >= metadata_maximum)
            fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
          work.max_metadata_bytes = metadata_maximum - transaction_bytes;
          if (kind == KIRINO_MEDIA_VIDEO && w.header.random_access) {
            auto verified = verify_hevc_header_references(budget_, actual->payload,
                                                          AccessUnitExtent::complete, work);
            operation.consume(consumed);
            switch (verified.reason) {
            case HEVCHeaderVerificationReason::acquired:
              break;
            case HEVCHeaderVerificationReason::limit:
              fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
            case HEVCHeaderVerificationReason::deadline:
              fail(KIRINO_LIMIT, KIRINO_RESUME_DEADLINE);
            case HEVCHeaderVerificationReason::cancelled:
              fail(KIRINO_CANCELLED, KIRINO_RESUME_CANCELLED);
            case HEVCHeaderVerificationReason::no_memory:
              fail(KIRINO_NO_MEMORY, KIRINO_RESUME_LIMIT);
            case HEVCHeaderVerificationReason::unsupported_profile:
              fail(KIRINO_UNSUPPORTED, KIRINO_RESUME_PROFILE);
            case HEVCHeaderVerificationReason::incomplete_access_unit:
              fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
            default:
              fail(KIRINO_INVALID_DATA, KIRINO_RESUME_INITIALIZATION);
            }
            retained_header_bytes +=
                verified.references->headers.capacity() * sizeof(HEVCHeaderFact) +
                sizeof(HEVCHeaderReferences) + 1024;
            headers.push_back(std::move(verified.references));
          } else if (kind == KIRINO_MEDIA_AUDIO) {
            const auto header = inspect_latm_header(actual->payload, work);
            operation.consume(consumed);
            switch (header.reason) {
            case LATMHeaderReason::acquired_crc_unverified:
              break;
            case LATMHeaderReason::limit:
              fail(KIRINO_LIMIT, KIRINO_RESUME_LIMIT);
            case LATMHeaderReason::deadline:
              fail(KIRINO_LIMIT, KIRINO_RESUME_DEADLINE);
            case LATMHeaderReason::cancelled:
              fail(KIRINO_CANCELLED, KIRINO_RESUME_CANCELLED);
            case LATMHeaderReason::unsupported:
              fail(KIRINO_UNSUPPORTED, KIRINO_RESUME_PROFILE);
            case LATMHeaderReason::missing_configuration:
              fail(KIRINO_AGAIN, KIRINO_RESUME_AUDIO_STATE);
            case LATMHeaderReason::incomplete:
              fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
            case LATMHeaderReason::malformed:
              fail(KIRINO_INVALID_DATA, KIRINO_RESUME_INITIALIZATION);
            }
            if (!header.header.channel_configuration)
              fail(KIRINO_AGAIN, KIRINO_RESUME_AUDIO_STATE);
            if (raw_begin)
              fail(KIRINO_AGAIN, KIRINO_RESUME_AUDIO_STATE);
            terminal_durations[i] = {header.header.frame_samples,
                                     int32_t(header.header.sample_rate), w.header.epoch, true};
          } else if (kind == KIRINO_MEDIA_CAPTION)
            fail(KIRINO_AGAIN, KIRINO_RESUME_SUBTITLE_STATE);
          if (!i)
            first = actual;
          if (first && w.header.track.value == expected[0].header.track.value &&
              !matches_presentation_binding(expected[0].header, first->header, w.header,
                                            actual->header))
            fail(KIRINO_SOURCE_CHANGED, KIRINO_RESUME_CHANGED);
          matched[i] = true;
          replay_pts[i] = actual->header.pts;
          ++report.compared_witnesses;
        }
      }
    };
    for (size_t begin = 0; begin < raw.size();) {
      const auto count = std::min<size_t>(1024, raw.size() - begin);
      operation.consume(count);
      const auto status = replay.feed(std::span(raw).subspan(begin, count), raw_begin + begin);
      if (status != KIRINO_OK)
        fail(status, KIRINO_RESUME_BOOTSTRAP);
      begin += count;
      drain();
    }
    drain();
    if (!std::all_of(matched.begin(), matched.begin() + expected.size(),
                     [](bool v) { return v; }) ||
        replay.diagnostics().malformed || replay.diagnostics().discontinuities)
      fail(KIRINO_AGAIN, KIRINO_RESUME_BOOTSTRAP);
    operation.check();
    if (!std::all_of(expected.begin(), expected.end(),
                     [&](const auto &w) { return authority(w, primary); }))
      fail(KIRINO_AGAIN, KIRINO_RESUME_SCOPE);
    KirinoResumeProofView view{};
    view.observation = chosen->header.observation;
    view.track = chosen->header.track;
    view.service = chosen->configuration->data.description.service;
    view.native_epoch = chosen->header.epoch;
    view.configuration_revision = chosen->header.configuration_revision;
    view.raw_begin = raw_begin;
    view.raw_end = raw_end;
    view.media_begin = chosen->header.input_range->begin;
    view.media_end = chosen->header.input_range->end;
    view.parse_end = parse_end;
    for (const auto &w : expected) {
      view.media_begin = std::min(view.media_begin, w.header.input_range->begin);
      view.media_end = std::max(view.media_end, w.header.input_range->end);
    }
    view.bootstrap_begin = *chosen->bootstrap_begin;
    view.bootstrap_end = bootstrap_end;
    view.original_pts = chosen->header.pts;
    view.replay_pts = replay_pts[0];
    view.source_ntp = s.ntp;
    view.source_pts_offset = s.pts_offset;
    view.source_dts_offset = s.dts_offset;
    view.source_timescale = s.timescale;
    view.witness_count = expected.size();
    view.head_coverage = source_head_ && !raw_begin && s.initial_media_head;
    for (const auto &track : root->inventory->tracks) {
      if (track->data.description.service.value != view.service.value)
        continue;
      if (std::none_of(expected.begin(), expected.end(), [&](const auto &w) {
            const auto &t = *w.header.source_timing;
            return w.header.track.value == track->data.description.track.value &&
                   t.initial_media_head && t.ordinal_qualified && !t.access_unit_index &&
                   t.mpu_head && w.header.input_range->begin == t.mpu_head->begin;
          }))
        view.head_coverage = false;
    }
    view.selected_component_coverage = true;
    const auto duration =
        observed_duration(expected, std::span(terminal_durations).first(expected.size()));
    view.duration_state = duration.state;
    view.duration = duration.observed_hull;
    view.access_unit_duration = terminal_durations[0];
    view.duration_missing_evidence = KIRINO_RESUME_DURATION_MISSING_TERMINAL;
    if (!view.head_coverage)
      view.duration_missing_evidence |= KIRINO_RESUME_DURATION_MISSING_HEAD;
    for (const auto &w : expected)
      if (w.configuration->data.description.kind == KIRINO_MEDIA_VIDEO)
        view.duration_missing_evidence |= KIRINO_RESUME_DURATION_MISSING_VIDEO_DURATION;
    operation.check();
    auto proof = std::shared_ptr<const ResumeProof>(
        new ResumeProof(view, std::move(raw), std::move(expected), metadata, std::move(raw_owner),
                        std::move(headers)),
        std::default_delete<const ResumeProof>{}, ReservationAllocator<ResumeProof>{metadata});
    operation.check();
    current_ = proof;
    out = std::move(proof);
    report.reason = KIRINO_RESUME_ACQUIRED;
    return KIRINO_OK;
  } catch (const Failure &f) {
    report.reason = f.reason;
    return f.status;
  } catch (const api::Error &e) {
    report.reason = e.status == KIRINO_LIMIT ? KIRINO_RESUME_LIMIT : KIRINO_RESUME_IO;
    return e.status;
  } catch (const std::bad_alloc &) {
    report.reason = KIRINO_RESUME_LIMIT;
    return KIRINO_NO_MEMORY;
  } catch (...) {
    report.reason = KIRINO_RESUME_IO;
    return KIRINO_INVALID_DATA;
  }
}
} // namespace kirino::mmt
