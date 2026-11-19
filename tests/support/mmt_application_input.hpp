// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "check.hpp"
#include "kirino/mmt_application_data.h"
#include "mmt_application_fixture.hpp"
#include <chrono>
#include <memory>
#include <source_location>
#include <string_view>
#include <thread>

namespace mmt_application_test {
using namespace mmt_application_fixture;
using Analysis = std::unique_ptr<KirinoAnalysis, decltype(&kirino_analysis_destroy)>;
using Snapshot = std::unique_ptr<KirinoSISnapshot, decltype(&kirino_si_snapshot_release)>;
using Data =
    std::unique_ptr<KirinoMMTApplicationData, decltype(&kirino_mmt_application_data_release)>;
using Page =
    std::unique_ptr<KirinoMMTApplicationPage, decltype(&kirino_mmt_application_page_release)>;
using Resource = std::unique_ptr<KirinoMMTApplicationResource,
                                 decltype(&kirino_mmt_application_resource_release)>;

Data create(KirinoMMTApplicationLimits limits = {}) {
  KirinoMMTApplicationData *out = nullptr;
  CHECK_EQ(kirino_mmt_application_data_create(&limits, &out), KIRINO_OK);
  return {out, kirino_mmt_application_data_release};
}

Page read(Data &data, const KirinoMMTApplicationCursor *cursor = nullptr,
          KirinoStatus expected = KIRINO_OK,
          std::source_location caller = std::source_location::current()) {
  KirinoMMTApplicationPage *out = nullptr;
  const auto status = kirino_mmt_application_data_read(data.get(), cursor, &out);
  if (status != expected) {
    if (out)
      kirino_mmt_application_page_release(out);
    throw std::runtime_error(std::string(caller.file_name()) + ":" + std::to_string(caller.line()) +
                             ": read status " + std::to_string(status) + ", expected " +
                             std::to_string(expected));
  }
  CHECK_EQ(out != nullptr, expected == KIRINO_OK);
  return {out, kirino_mmt_application_page_release};
}

const KirinoMMTApplicationPageView &view(const Page &page) {
  return *kirino_mmt_application_page_view(page.get());
}

std::string_view string(KirinoBytesView bytes) {
  return {reinterpret_cast<const char *>(bytes.data), bytes.size};
}

struct Input {
  Analysis analysis{nullptr, kirino_analysis_destroy};
  uint64_t offset = 0;
  KirinoServiceID service{}, other{};

  explicit Input(KirinoAnalysisMode mode = KIRINO_ANALYSIS_CONTINUOUS, size_t input_limit = 0,
                 KirinoSourceIdentity *identity = nullptr) {
    KirinoAnalysisConfig config{};
    config.identity = identity;
    config.transport = KIRINO_TRANSPORT_MMT;
    config.mode = mode;
    config.max_input_bytes = input_limit;
    KirinoAnalysis *out = nullptr;
    CHECK_EQ(kirino_analysis_create(&config, &out), KIRINO_OK);
    analysis.reset(out);
    auto wire = signal(1,
                       mmt_package_fixture::package_list(
                           1, {{service_package, mpt_packet}, {other_package, other_mpt_packet}}),
                       0);
    append(wire, signal(1, mpt(declaration()), mpt_packet));
    append(wire, signal(1, mpt(declaration(ait_packet + 2), 8, other_package), other_mpt_packet));
    feed(std::move(wire));
    KirinoSISnapshot *raw = nullptr;
    CHECK_EQ(kirino_analysis_snapshot(analysis.get(), 0, &raw), KIRINO_OK);
    Snapshot snapshot(raw, kirino_si_snapshot_release);
    const auto &v = *kirino_si_snapshot_view(snapshot.get());
    CHECK_EQ(v.service_count, 2u);
    KirinoAcquisitionSummary summary{};
    CHECK_EQ(kirino_analysis_query(analysis.get(), &summary), KIRINO_OK);
    CHECK_EQ(summary.selection.selected_service.value, 0u);
    for (size_t i = 0; i < v.service_count; ++i) {
      const auto &s = v.services[i];
      const auto package = s.transport.value.mmt.package_id;
      CHECK_EQ(package.size, 2u);
      (package.data[1] == service_package ? service : other) = s.id;
    }
    CHECK(service.value && other.value);
  }

  void feed(Bytes wire, KirinoStatus expected = KIRINO_OK) {
    input_test::pad_tlv(wire);
    CHECK_EQ(kirino_analysis_feed(analysis.get(), wire.data(), wire.size(), offset), expected);
    offset += wire.size();
  }

  void attach(Data &data, KirinoServiceID id = {}) {
    CHECK_EQ(kirino_analysis_set_mmt_application_data(analysis.get(), data.get(),
                                                      id.value ? id : service),
             KIRINO_OK);
  }

  void route(std::optional<uint16_t> dt = {}, uint8_t version = 8, uint8_t resolution = 0,
             uint16_t pid = ait_packet) {
    auto descriptor = declaration(pid, dt);
    descriptor[4] = (descriptor[4] & 0x0f) | (resolution << 4);
    feed(signal(version + 1, mpt(std::move(descriptor), version), mpt_packet));
  }

  void table(uint8_t sequence, uint8_t version, bool broadcast = false, uint8_t control = 1) {
    feed(signal(sequence, ait(application_descriptors(broadcast), version, control), ait_packet));
  }
};

template <class Ready>
auto await_resource_update(Ready ready,
                           std::source_location caller = std::source_location::current()) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  auto result = ready();
  while (!result && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    result = ready();
  }
  if (!result)
    throw std::runtime_error(std::string(caller.file_name()) + ":" + std::to_string(caller.line()) +
                             ": resource wait expired");
  return result;
}

Resource lookup(Data &data, const KirinoMMTApplicationResourceScope &scope, std::string_view path,
                KirinoMMTApplicationResourceStatus *status = nullptr) {
  KirinoMMTApplicationResourceResult out{};
  CHECK_EQ(kirino_mmt_application_data_resource(data.get(), &scope,
                                                reinterpret_cast<const uint8_t *>(path.data()),
                                                path.size(), &out),
           KIRINO_OK);
  CHECK_EQ(out.resource != nullptr, out.status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  if (status)
    *status = out.status;
  return {out.resource, kirino_mmt_application_resource_release};
}

Page await_directory(Data &data, size_t count = 1,
                     std::source_location caller = std::source_location::current()) {
  return await_resource_update(
      [&]() -> Page {
        auto page = read(data);
        if (view(page).baseline.directory_count != count)
          page.reset();
        return page;
      },
      caller);
}

void attach_type1(Input &input, Data &data) {
  input.attach(data);
  input.feed(signal(2,
                    mpt(declaration(ait_packet, dt_packet), 9, service_package,
                        {{data_packet, data_tag}, {other_asset_packet, other_asset_tag}}),
                    mpt_packet));
  input.table(1, 1, true);
}

} // namespace mmt_application_test
