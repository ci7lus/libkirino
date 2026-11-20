// SPDX-License-Identifier: MPL-2.0
#include "application_clock.hpp"

namespace kirino::mmt {
ApplicationActivation::ApplicationActivation(uint64_t offset, const ApplicationClock &latest) {
  original.offset = offset;
  if (latest && latest->value.qualified && latest->value.offset < offset)
    original.before = latest;
  else if (latest && !latest->value.qualified)
    original.interrupted = true;
}

void ApplicationActivation::Window::observe(const ApplicationClock &clock) noexcept {
  if (!offset || after)
    return;
  if (!clock || !clock->value.qualified) {
    interrupted = true;
    before.reset();
    return;
  }
  const auto &next = clock->value;
  if (next.offset < offset) {
    // Async resource publication uses a conservative end of input quantum.
    if (!interrupted)
      before = clock;
    return;
  }
  if (interrupted)
    return;
  if (before && (!timing::same_clock_domain(before->value, next) || before->value.utc > next.utc ||
                 before->value.gap_serial != next.gap_serial)) {
    interrupted = true;
    return;
  }
  after = clock;
}

void ApplicationActivation::reconfirm(uint64_t offset, const ApplicationClock &latest) noexcept {
  if (!latest || !latest->value.qualified)
    return;
  const auto complete = [&](const Window &window) {
    return window.before && window.after && !window.interrupted &&
           timing::same_clock_domain(window.after->value, latest->value);
  };
  if (complete(original) || complete(recovery))
    return;
  if (recovery.offset && !recovery.interrupted && recovery.before &&
      timing::same_clock_domain(recovery.before->value, latest->value))
    return;
  recovery = ApplicationActivation(offset, latest).original;
}
} // namespace kirino::mmt
