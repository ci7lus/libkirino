// SPDX-License-Identifier: MPL-2.0
#include "KirinoInputBridge.h"
#include <atomic>
#include <new>

struct KirinoAppleInput {
  std::atomic<unsigned> references{1};
  KirinoSource callbacks;

  explicit KirinoAppleInput(KirinoSource value) : callbacks(value) {
    callbacks.retain(callbacks.context);
  }

  ~KirinoAppleInput() { callbacks.release(callbacks.context); }
};

extern "C" KirinoAppleInput *kirino_apple_input_create(KirinoSource callbacks) {
  if (!callbacks.info || !callbacks.read || !callbacks.seek || !callbacks.cancel ||
      !callbacks.retain || !callbacks.release)
    return nullptr;
  return new (std::nothrow) KirinoAppleInput(callbacks);
}

extern "C" void kirino_apple_input_release(KirinoAppleInput *input) {
  if (input && input->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete input;
}

extern "C" KirinoSource kirino_apple_input_source(KirinoAppleInput *input) {
  return {input,
          [](void *p) {
            auto &c = static_cast<KirinoAppleInput *>(p)->callbacks;
            return c.info(c.context);
          },
          [](void *p, uint8_t *bytes, size_t count) {
            auto &c = static_cast<KirinoAppleInput *>(p)->callbacks;
            return c.read(c.context, bytes, count);
          },
          [](void *p, int64_t offset, KirinoSeekWhence whence) {
            auto &c = static_cast<KirinoAppleInput *>(p)->callbacks;
            return c.seek(c.context, offset, whence);
          },
          [](void *p) {
            auto &c = static_cast<KirinoAppleInput *>(p)->callbacks;
            c.cancel(c.context);
          },
          [](void *p) {
            static_cast<KirinoAppleInput *>(p)->references.fetch_add(1, std::memory_order_relaxed);
          },
          [](void *p) { kirino_apple_input_release(static_cast<KirinoAppleInput *>(p)); }};
}
