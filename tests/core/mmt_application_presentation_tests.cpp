// SPDX-License-Identifier: MPL-2.0
#include "kirino/mmt_application_presentation.h"
#include "mmt_application_input.hpp"
#include <iostream>

namespace {
using namespace mmt_application_test;
using ApplicationSnapshot = std::unique_ptr<KirinoMMTApplicationSnapshot,
                                            decltype(&kirino_mmt_application_snapshot_release)>;

ApplicationSnapshot snapshot(Data &data) {
  KirinoMMTApplicationSnapshot *out = nullptr;
  CHECK_EQ(kirino_mmt_application_data_snapshot(data.get(), &out), KIRINO_OK);
  return {out, kirino_mmt_application_snapshot_release};
}

Resource lookup_snapshot(ApplicationSnapshot &snapshot,
                         const KirinoMMTApplicationResourceScope &scope, std::string_view path) {
  KirinoMMTApplicationResourceResult out{};
  CHECK_EQ(kirino_mmt_application_snapshot_resource(snapshot.get(), &scope,
                                                    reinterpret_cast<const uint8_t *>(path.data()),
                                                    path.size(), &out),
           KIRINO_OK);
  return {out.resource, kirino_mmt_application_resource_release};
}

void historical_directory_owns_exact_files() {
  Input input;
  auto data = create();
  attach_type1(input, data);
  auto initial = snapshot(data);
  Bytes first = signal(1, ddmt(), dt_packet);
  append_resources(first, data_packet, data_tag, dt_packet, 2, html);
  input.feed(std::move(first));
  const auto a = await_directory(data);
  const auto a_scope = view(a).baseline.directories[0].scope;
  auto a_snapshot = snapshot(data);
  const auto a_body =
      await_resource_update([&] { return lookup_snapshot(a_snapshot, a_scope, broadcast_path); });
  const auto style =
      await_resource_update([&] { return lookup_snapshot(a_snapshot, a_scope, "ui/theme.css"); });
  const std::string replacement = "future page";
  Bytes next;
  append_resources(next, data_packet, data_tag, dt_packet, 3, replacement, 4, 4, 4);
  input.feed(std::move(next));
  Page b{nullptr, kirino_mmt_application_page_release};
  b = await_resource_update([&]() -> Page {
    auto p = await_directory(data);
    if (view(p).baseline.directories[0].scope.directory_incarnation ==
        a_scope.directory_incarnation)
      p.reset();
    return p;
  });
  auto b_snapshot = snapshot(data);
  const auto b_scope = view(b).baseline.directories[0].scope;
  const auto b_body =
      await_resource_update([&] { return lookup_snapshot(b_snapshot, b_scope, broadcast_path); });
  const auto old_again = lookup_snapshot(b_snapshot, a_scope, broadcast_path);
  CHECK(old_again);
  CHECK_EQ(string(kirino_mmt_application_resource_view(old_again.get())->body), html);
  CHECK_EQ(string(kirino_mmt_application_resource_view(b_body.get())->body), replacement);
  CHECK_EQ(string(kirino_mmt_application_resource_view(style.get())->body), css);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(input.analysis.get(), nullptr, {}), KIRINO_OK);
  data.reset();
  const auto detached = lookup_snapshot(a_snapshot, a_scope, broadcast_path);
  CHECK_EQ(string(kirino_mmt_application_resource_view(detached.get())->body), html);
}

void resource_snapshot_budget_and_detach() {
  Input input;
  auto data = create({2, 16 * 1024, 4096});
  attach_type1(input, data);
  auto initial = snapshot(data);
  const std::string first(3000, 'a'), replacement(3000, 'b');
  Bytes wire = signal(1, ddmt(), dt_packet);
  append_resources(wire, data_packet, data_tag, dt_packet, 2, first);
  input.feed(std::move(wire));
  const auto a = await_directory(data);
  const auto a_scope = view(a).baseline.directories[0].scope;
  auto old = snapshot(data);
  await_resource_update([&] { return lookup_snapshot(old, a_scope, broadcast_path); }).reset();
  wire.clear();
  append_resources(wire, data_packet, data_tag, dt_packet, 3, replacement, 4, 4, 4);
  input.feed(std::move(wire));
  auto b = await_resource_update([&]() -> Page {
    auto p = await_directory(data);
    if (view(p).baseline.directories[0].scope.directory_incarnation ==
        a_scope.directory_incarnation)
      p.reset();
    return p;
  });
  const auto b_scope = view(b).baseline.directories[0].scope;
  await_resource_update([&] {
    KirinoMMTApplicationResourceStatus status{};
    CHECK(!lookup(data, b_scope, broadcast_path, &status));
    return status == KIRINO_MMT_APPLICATION_RESOURCE_LIMITED;
  });
  old.reset();
  initial.reset();
  input.feed(data_unit(data_packet, 7, 4, 1, bytes(replacement)));
  const auto body = await_resource_update([&] { return lookup(data, b_scope, broadcast_path); });
  CHECK_EQ(string(kirino_mmt_application_resource_view(body.get())->body), replacement);
  std::vector<ApplicationSnapshot> held;
  for (size_t i = 0; i < 64; ++i) {
    KirinoMMTApplicationSnapshot *out = nullptr;
    const auto status = kirino_mmt_application_data_snapshot(data.get(), &out);
    if (status == KIRINO_LIMIT) {
      CHECK(!out);
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(out, kirino_mmt_application_snapshot_release);
  }
  CHECK(!held.empty());
  CHECK(held.size() < 64);
  held.clear();
  CHECK(snapshot(data));
}
} // namespace

int main() {
  try {
    historical_directory_owns_exact_files();
    resource_snapshot_budget_and_detach();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
