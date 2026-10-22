// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "kirino/dvr.h"
#include "packet_store.hpp"
#include "transport/ts_framer.hpp"
#include <atomic>
#include <condition_variable>

struct KirinoDVR : kirino::transport::PacketSink {
  std::atomic<size_t> references{1};
  KirinoDVRLimits limits;
  KirinoSourceIdentity *identity = nullptr;
  std::shared_ptr<kirino::dvr::Budget> budget;
  std::shared_ptr<kirino::dvr::Lease> control;
  std::unique_ptr<kirino::dvr::BytePageRing> store;
  std::unique_ptr<kirino::transport::TSFramer> framer;
  mutable std::mutex mutex;
  std::condition_variable changed;
  bool finished = false;
  KirinoDVRReason reason = KIRINO_DVR_PENDING;
  explicit KirinoDVR(KirinoSourceIdentity *, KirinoDVRLimits);
  ~KirinoDVR();
  void packet(std::span<const uint8_t>, uint64_t, size_t) override;
  void gap(uint64_t) override;
};

struct KirinoDVRBytes {
  std::atomic<size_t> references{1};
  std::shared_ptr<kirino::dvr::Lease> lease;
};
