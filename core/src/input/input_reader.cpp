// SPDX-License-Identifier: MPL-2.0
#include "input_internal.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>

namespace kirino {
InputReader::InputReader(const KirinoSource &input) : source(input) {
  source.retain(source.context);
  try {
    watchdog = std::thread([this] { watch(); });
  } catch (...) {
    source.release(source.context);
    throw;
  }
}

InputReader::~InputReader() {
  {
    std::lock_guard lock(mutex);
    stopping = true;
    changed.notify_all();
  }
  if (watchdog.joinable())
    watchdog.join();
  source.release(source.context);
}

const InputReader *InputReader::physical_owner() const noexcept {
  const auto *reader = this;
  for (unsigned depth = 0; depth < 16; ++depth) {
    const auto &source = reader->source;
    const auto *input = static_cast<const KirinoInput *>(source.context);
    const auto wrapper = kirino_input_source(const_cast<KirinoInput *>(input));
    if (!input || source.info != wrapper.info || source.read != wrapper.read ||
        source.seek != wrapper.seek || source.cancel != wrapper.cancel ||
        source.retain != wrapper.retain || source.release != wrapper.release)
      return reader;
    reader = &input->reader;
  }
  return nullptr;
}

InputReader *InputReader::physical_owner() noexcept {
  return const_cast<InputReader *>(static_cast<const InputReader *>(this)->physical_owner());
}

bool InputReader::aliases(const InputReader &other) const noexcept {
  const auto *a = physical_owner(), *b = other.physical_owner();
  return !a || !b || a->source.context == b->source.context;
}

void InputReader::set_status(KirinoStatus value) noexcept {
  auto expected = terminal.load();
  while (expected == KIRINO_OK || (value == KIRINO_SOURCE_CHANGED && expected == KIRINO_END)) {
    if (terminal.compare_exchange_weak(expected, value))
      return;
  }
}

void InputReader::begin(uint64_t byte_count, uint64_t read_count, uint32_t milliseconds) {
  std::lock_guard lock(mutex);
  bytes = reads = 0;
  byte_limit = byte_count;
  read_limit = read_count;
  limit = ReadLimit::none;
  budget_active = true;
  remaining = std::chrono::milliseconds(milliseconds);
  deadline = std::chrono::steady_clock::now() + remaining;
  ++generation;
  armed = true;
  changed.notify_all();
}

void InputReader::end() {
  std::lock_guard lock(mutex);
  budget_active = false;
  armed = false;
  ++generation;
  changed.notify_all();
}

void InputReader::suspend_deadline(bool suspended) {
  std::lock_guard lock(mutex);
  if (suspended == deadline_suspended)
    return;
  auto now = std::chrono::steady_clock::now();
  if (suspended && armed)
    remaining = std::max(deadline - now, decltype(remaining)::zero());
  if (!suspended && armed)
    deadline = now + remaining;
  deadline_suspended = suspended;
  ++generation;
  changed.notify_all();
}

void InputReader::cancel() noexcept {
  auto old = terminal.load();
  while ((old == KIRINO_OK || old == KIRINO_END) &&
         !terminal.compare_exchange_weak(old, KIRINO_CANCELLED)) {
  }
  changed.notify_all();
  try {
    source.cancel(source.context);
  } catch (...) {
  }
}

void InputReader::seek_completed() noexcept {
  auto expected = KIRINO_END;
  terminal.compare_exchange_strong(expected, KIRINO_OK);
}

bool InputReader::interrupted() const noexcept {
  auto value = status();
  return value == KIRINO_CANCELLED || value == KIRINO_LIMIT || value == KIRINO_SOURCE_CHANGED;
}

KirinoSourceInfo InputReader::info() const noexcept {
  try {
    return source.info(source.context);
  } catch (...) {
    return {};
  }
}

void InputReader::watch() noexcept {
  std::unique_lock lock(mutex);
  while (!stopping) {
    changed.wait(lock, [&] { return stopping || (armed && !deadline_suspended); });
    if (stopping)
      break;
    auto token = generation;
    if (changed.wait_until(lock, deadline, [&] {
          return stopping || !armed || deadline_suspended || generation != token;
        }))
      continue;
    armed = false;
    set_limit(ReadLimit::deadline);
    lock.unlock();
    try {
      source.cancel(source.context);
    } catch (...) {
    }
    lock.lock();
  }
}

KirinoReadResult InputReader::read(uint8_t *buffer, size_t capacity) noexcept {
  try {
    for (;;) {
      if (interrupted())
        return {status(), 0, 0};
      if (!buffer || !capacity)
        return {KIRINO_INVALID_DATA, 0, 0};
      if (budget_active && (bytes >= byte_limit || reads >= read_limit)) {
        set_limit(bytes >= byte_limit ? ReadLimit::bytes : ReadLimit::reads);
        return {KIRINO_LIMIT, 0, 0};
      }
      auto count =
          budget_active ? size_t(std::min<uint64_t>(capacity, byte_limit - bytes)) : capacity;
      ++reads;
      auto result = source.read(source.context, buffer, count);
      if (interrupted())
        return {status(), 0, 0};
      if (result.count > count || (result.status != KIRINO_OK && result.count) ||
          (result.status == KIRINO_OK && !result.count) ||
          result.physical_offset > UINT64_MAX - result.count) {
        set_status(KIRINO_INVALID_DATA);
        return {KIRINO_INVALID_DATA, 0, 0};
      }
      if (result.status == KIRINO_AGAIN) {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::milliseconds(2), [&] { return interrupted(); });
        continue;
      }
      if (result.status == KIRINO_OK) {
        bytes += result.count;
        return result;
      }
      if (result.status == KIRINO_END && !info().finite)
        result.status = KIRINO_IO_ERROR;
      set_status(result.status);
      return result;
    }
  } catch (const std::bad_alloc &) {
    set_status(KIRINO_NO_MEMORY);
    return {KIRINO_NO_MEMORY, 0, 0};
  } catch (...) {
    set_status(KIRINO_IO_ERROR);
    return {KIRINO_IO_ERROR, 0, 0};
  }
}

KirinoSeekResult InputReader::seek(int64_t offset, KirinoSeekWhence whence) noexcept {
  try {
    if (interrupted())
      return {status(), -1};
    if (!info().seekable || !source.seek)
      return {KIRINO_UNSUPPORTED, -1};
    auto result = source.seek(source.context, offset, whence);
    if (result.status == KIRINO_OK && result.actual_offset < 0)
      result.status = KIRINO_IO_ERROR;
    if (result.status == KIRINO_OK)
      seek_completed();
    else if (result.status != KIRINO_UNSUPPORTED)
      set_status(result.status);
    return result;
  } catch (...) {
    set_status(KIRINO_IO_ERROR);
    return {KIRINO_IO_ERROR, -1};
  }
}
} // namespace kirino

KirinoInput::KirinoInput(const KirinoSource &source, KirinoInputConfig requested)
    : reader(source), config(requested) {
  if (!config.max_probe_bytes)
    config.max_probe_bytes = kirino::input_probe_outer_bytes;
  if (!config.max_probe_reads)
    config.max_probe_reads = 4096;
  if (!config.max_probe_milliseconds)
    config.max_probe_milliseconds = 1000;
  if (!config.max_retained_bytes)
    config.max_retained_bytes = size_t(std::min<uint64_t>(config.max_probe_bytes, SIZE_MAX));
  if (config.identity) {
    identity = config.identity;
    kirino_source_identity_retain(identity);
  } else {
    auto status = kirino_source_identity_create(&identity);
    if (status != KIRINO_OK)
      throw kirino::api::Error{status};
  }
  info.source = identity->id;
  info.identification_profiles = KIRINO_IDENTIFY_TS_WRAPPERS | KIRINO_IDENTIFY_TLV |
                                 KIRINO_IDENTIFY_MMTP_V0_UDP | KIRINO_IDENTIFY_MMTP_V0_HCFB;
}

KirinoInput::~KirinoInput() { kirino_source_identity_release(identity); }

KirinoStatus KirinoInput::probe() {
  if (probe_result)
    return *probe_result;
  info.state = KIRINO_INPUT_INSUFFICIENT;
  auto limit = std::min<uint64_t>(config.max_probe_bytes, config.max_retained_bytes);
  reader.begin(limit, config.max_probe_reads, config.max_probe_milliseconds);

  struct End {
    kirino::InputReader &reader;

    ~End() { reader.end(); }
  } end{reader};

  std::array<uint8_t, 4096> buffer{};
  KirinoStatus result = KIRINO_OK;
  size_t classified = 0;
  auto identify = [&](kirino::ProbeBoundary boundary) {
    auto classified = kirino::classify_input(prefix, boundary);
    info.candidate_mask = classified.candidates;
    info.inner_reason = classified.inner_reason;
    if (classified.outer == KIRINO_OUTER_UNKNOWN)
      return false;
    info.outer = classified.outer;
    info.inner = classified.inner;
    info.observed_profiles = classified.observed_profiles;
    info.leading_bytes = classified.leading_bytes;
    info.packet_count = classified.packets;
    info.state = KIRINO_INPUT_IDENTIFIED;
    info.hint_mismatch =
        (config.hint_outer != KIRINO_OUTER_UNKNOWN && config.hint_outer != info.outer) ||
        (config.hint_inner != KIRINO_INNER_UNKNOWN && info.inner != KIRINO_INNER_UNKNOWN &&
         config.hint_inner != info.inner);
    // Live input can begin with null, malformed or context-less packets;
    // the caller expecting MMT reads on until its byte limit. At the end a
    // missing context still leaves the inner format undecided.
    if (config.wait_for_mmt_context && info.outer == KIRINO_OUTER_TLV &&
        info.inner == KIRINO_INNER_UNKNOWN &&
        (boundary == kirino::ProbeBoundary::more ||
         (info.inner_reason & KIRINO_INNER_REASON_CONTEXT_MISSING)))
      return false;
    return true;
  };
  while (true) {
    auto read = reader.read(buffer.data(),
                            size_t(std::min<uint64_t>(buffer.size(), limit - prefix.size())));
    if (read.status != KIRINO_OK) {
      result = read.status;
      if (result == KIRINO_END && reader.info().finite &&
          identify(kirino::ProbeBoundary::finite_end))
        result = KIRINO_OK;
      break;
    }
    if (prefix.empty())
      info.observed_begin = cursor = read.physical_offset;
    else if (read.physical_offset != info.observed_begin + prefix.size()) {
      result = KIRINO_INVALID_DATA;
      break;
    }
    prefix.insert(prefix.end(), buffer.begin(), buffer.begin() + read.count);
    info.observed_end = read.physical_offset + read.count;
    info.observed_bytes = prefix.size();
    info.retained_bytes = prefix.size();
    // Classification rescans the whole prefix. Rescanning after every read
    // is quadratic in a large MMT prefix whose context comes late, so past
    // 64 KiB wait for an eighth more data.
    if (prefix.size() == limit || prefix.size() <= 64 * 1024 ||
        prefix.size() - classified >= classified / 8) {
      classified = prefix.size();
      if (identify(kirino::ProbeBoundary::more))
        break;
    }
    if (prefix.size() == limit) {
      result = KIRINO_LIMIT;
      break;
    }
  }
  info.read_count = reader.read_count();
  if (result != KIRINO_OK) {
    if (info.outer == KIRINO_OUTER_UNKNOWN)
      info.state = KIRINO_INPUT_UNRECOGNIZED;
    if (result == KIRINO_END)
      info.end_reason = KIRINO_INPUT_END_EOF;
    else if (result == KIRINO_CANCELLED)
      info.end_reason = KIRINO_INPUT_END_CANCELLED;
    else if (result == KIRINO_LIMIT) {
      const auto cause = reader.limit_reason();
      info.end_reason = prefix.size() >= limit || cause == kirino::ReadLimit::bytes
                            ? KIRINO_INPUT_END_BYTE_LIMIT
                        : cause == kirino::ReadLimit::reads    ? KIRINO_INPUT_END_READ_LIMIT
                        : cause == kirino::ReadLimit::deadline ? KIRINO_INPUT_END_DEADLINE
                                                               : KIRINO_INPUT_END_NONE;
    } else
      info.end_reason = KIRINO_INPUT_END_IO_ERROR;
  }
  probe_result = result;
  return result;
}

KirinoReadResult KirinoInput::read(uint8_t *buffer, size_t capacity) noexcept {
  if (reader.interrupted())
    return {reader.status(), 0, 0};
  if (!probe_result || *probe_result != KIRINO_OK)
    return {KIRINO_UNSUPPORTED, 0, 0};
  if (!buffer || !capacity)
    return {KIRINO_INVALID_DATA, 0, 0};
  if (prefix_cursor < prefix.size()) {
    auto count = std::min(capacity, prefix.size() - prefix_cursor);
    uint64_t offset = info.observed_begin + prefix_cursor;
    std::memcpy(buffer, prefix.data() + prefix_cursor, count);
    prefix_cursor += count;
    cursor = offset + count;
    return {KIRINO_OK, count, offset};
  }
  auto result = reader.read(buffer, capacity);
  if (result.status == KIRINO_OK)
    cursor = result.physical_offset + result.count;
  return result;
}

KirinoSeekResult KirinoInput::seek(int64_t offset, KirinoSeekWhence whence) noexcept {
  auto capabilities = reader.info();
  if (whence == KIRINO_SEEK_CUR || whence == KIRINO_SEEK_END) {
    auto base = whence == KIRINO_SEEK_CUR ? cursor : capabilities.length;
    if ((whence == KIRINO_SEEK_END && !capabilities.length_known) || base > INT64_MAX ||
        offset < -int64_t(base) || (offset > 0 && uint64_t(offset) > uint64_t(INT64_MAX) - base))
      return {KIRINO_UNSUPPORTED, -1};
    offset += int64_t(base);
    whence = KIRINO_SEEK_SET;
  }
  auto result = reader.seek(offset, whence);
  if (result.status == KIRINO_OK) {
    std::vector<uint8_t>().swap(prefix);
    prefix_cursor = 0;
    info.retained_bytes = 0;
    cursor = uint64_t(result.actual_offset);
  }
  return result;
}

extern "C" KirinoStatus kirino_input_create(const KirinoSource *source,
                                            const KirinoInputConfig *config, KirinoInput **out) {
  if (out)
    *out = nullptr;
  if (!out || !source || !source->info || !source->read || !source->cancel || !source->retain ||
      !source->release)
    return KIRINO_INVALID_DATA;
  auto requested = config ? *config : KirinoInputConfig{};
  if (requested.hint_outer < KIRINO_OUTER_UNKNOWN || requested.hint_outer > KIRINO_OUTER_TLV ||
      requested.hint_inner < KIRINO_INNER_UNKNOWN || requested.hint_inner > KIRINO_INNER_MMT)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = new KirinoInput(*source, requested);
    return KIRINO_OK;
  });
}

extern "C" KirinoStatus kirino_input_probe(KirinoInput *input) {
  if (!input)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] { return input->probe(); });
}

extern "C" void kirino_input_info(const KirinoInput *input, KirinoInputInfo *info) {
  if (info)
    *info = input ? input->info : KirinoInputInfo{};
}

extern "C" KirinoSource kirino_input_source(KirinoInput *input) {
  if (!input)
    return {};
  return {input,
          [](void *p) { return static_cast<KirinoInput *>(p)->reader.info(); },
          [](void *p, uint8_t *b, size_t n) { return static_cast<KirinoInput *>(p)->read(b, n); },
          [](void *p, int64_t o, KirinoSeekWhence w) {
            return static_cast<KirinoInput *>(p)->seek(o, w);
          },
          [](void *p) { kirino_input_cancel(static_cast<KirinoInput *>(p)); },
          [](void *p) { kirino_input_retain(static_cast<KirinoInput *>(p)); },
          [](void *p) { kirino_input_release(static_cast<KirinoInput *>(p)); }};
}

extern "C" void kirino_input_retain(KirinoInput *input) {
  if (input)
    input->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_input_release(KirinoInput *input) {
  if (input && input->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete input;
}

extern "C" void kirino_input_cancel(KirinoInput *input) {
  if (input)
    input->reader.cancel();
}
