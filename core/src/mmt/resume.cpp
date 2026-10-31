// SPDX-License-Identifier: MPL-2.0
#include "resume.hpp"
#include <algorithm>
#include <cstring>

namespace kirino::mmt {
bool matches_presentation_binding(const Sample::Header &original_origin,
                                  const Sample::Header &replay_origin,
                                  const Sample::Header &original,
                                  const Sample::Header &replay) noexcept {
  const auto &a = original_origin.pts, &b = replay_origin.pts;
  if (!a.valid || !b.valid || a.timescale <= 0 || b.timescale <= 0)
    return false;
  const auto matches = [&](KirinoTime x, KirinoTime y) {
    return x.valid && y.valid && x.timescale == a.timescale && y.timescale == b.timescale &&
           x.epoch == a.epoch && y.epoch == b.epoch &&
           (__int128(x.value) - a.value) * b.timescale ==
               (__int128(y.value) - b.value) * a.timescale;
  };
  return matches(original.pts, replay.pts) && matches(original.dts, replay.dts);
}
} // namespace kirino::mmt

extern "C" const KirinoResumeProofView *kirino_resume_proof_view(const KirinoResumeProof *p) {
  return p ? &p->value->view : nullptr;
}

extern "C" KirinoStatus kirino_resume_proof_copy(const KirinoResumeProof *p, uint64_t offset,
                                                 uint8_t *out, size_t capacity, size_t *copied) {
  if (copied)
    *copied = 0;
  if (!p || !copied || (!out && capacity) || offset > p->value->raw.size())
    return KIRINO_INVALID_DATA;
  *copied = std::min(capacity, p->value->raw.size() - size_t(offset));
  if (*copied)
    std::memcpy(out, p->value->raw.data() + offset, *copied);
  return KIRINO_OK;
}

extern "C" void kirino_resume_proof_retain(KirinoResumeProof *p) {
  if (p)
    p->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_resume_proof_release(KirinoResumeProof *p) {
  if (p && p->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete p;
}
