// SPDX-License-Identifier: MPL-2.0
#include "dvr/archive.hpp"
#include "dvr/transport_index.hpp"
#include "dvr_fixture.hpp"
#include <chrono>
#include <iostream>
using namespace dvr_test;

int main() {
  try {
    KirinoDVRLimits limits{};
    limits.max_total_bytes = 256 * 1024 * 1024;
    limits.max_past_bytes = limits.max_future_bytes = 64 * 1024 * 1024;
    limits.max_index_bytes = 8 * 1024 * 1024;
    limits.max_index_entries = 8192;
    limits.max_bootstrap_bytes = 8 * 1024 * 1024;
    limits.max_snapshot_bytes = 2 * 1024 * 1024;
    limits.max_readers = 4;
    limits.max_reader_bytes = 262144;
    limits.max_jobs = 4;
    limits.max_export_pin_bytes = 16 * 1024 * 1024;
    limits.max_writer_queue_bytes = 1024 * 1024;
    KirinoDVR *raw = nullptr;
    CHECK_EQ(kirino_dvr_create(nullptr, &limits, &raw, nullptr), KIRINO_OK);
    std::unique_ptr<KirinoDVR, decltype(&kirino_dvr_release)> d(raw, kirino_dvr_release);
    Stream seed;
    for (unsigned n = 0; n < 6000; ++n) {
      seed.headers();
      seed.pcr(90000 + n * 3003);
      seed.pes(90000 + n * 3003, mpeg2());
    }
    CHECK_EQ(kirino_dvr_feed(raw, seed.bytes.data(), seed.bytes.size(), 0, nullptr), KIRINO_OK);
    CHECK_EQ(raw->ts_index()->points().size(), 6000u);
    auto position = raw->ts_index()->position(raw->ts_index()->points().back());
    KirinoDVRWindowResult window{};
    KirinoDVRFailureDetail detail{};
    auto entered = dvr_test::enter_window(raw, &position, &window, &detail);
    if (entered != KIRINO_OK)
      std::cerr << "entry status=" << detail.native_status << " stage=" << detail.stage
                << " resource=" << detail.resource.kind
                << " requested=" << detail.resource.requested << " used=" << detail.resource.used
                << " limit=" << detail.resource.limit << '\n';
    CHECK_EQ(entered, KIRINO_OK);
    CHECK_EQ(window.state, KIRINO_DVR_ACTIVE);
    const auto playable = window.playable_end;
    Bytes payload;
    auto null = packet(0x1fff, 0);
    for (unsigned n = 0; n < 8192; ++n)
      payload.insert(payload.end(), null.begin(), null.end());
    const auto start = std::chrono::steady_clock::now();
    for (size_t at = 0; at < payload.size();) {
      const auto count = std::min(size_t(4096), payload.size() - at);
      CHECK_EQ(kirino_dvr_feed(raw, payload.data() + at, count, seed.bytes.size() + at, nullptr),
               KIRINO_OK);
      at += count;
    }
    CHECK_EQ(kirino_dvr_window(raw, &window), KIRINO_OK);
    const auto seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    CHECK_EQ(raw->reason, KIRINO_DVR_AVAILABLE);
    CHECK_EQ(window.state, KIRINO_DVR_ACTIVE);
    CHECK_EQ(window.accepted_end, seed.bytes.size() + payload.size());
    CHECK_EQ(window.playable_end, playable);
    KirinoDVRStatus state{};
    CHECK_EQ(kirino_dvr_status(raw, &state), KIRINO_OK);
    const auto rate = payload.size() / seconds;
    std::cout << "{\"indexPoints\":6000,\"bytes\":" << payload.size() << ",\"seconds\":" << seconds
              << ",\"bytesPerSecond\":" << rate << ",\"historyID\":" << state.dvr_id
              << ",\"receptionID\":" << state.reception_id
              << ",\"connectionRevision\":" << state.connection_revision
              << ",\"reservedBytes\":" << state.memory.reserved_bytes
              << ",\"lastHistoryEnd\":" << state.last_history_end.kind
              << ",\"errors\":0,\"keptUp\":" << (rate >= 2 * 1024 * 1024 ? "true" : "false")
              << "}\n";
    return rate >= 2 * 1024 * 1024 ? 0 : 2;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
