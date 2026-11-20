// SPDX-License-Identifier: MPL-2.0
#include "kirino/mmt_application_directory.h"
#include "mmt_application_input.hpp"
#include <iostream>

namespace {
using namespace mmt_application_test;
using Directory = std::unique_ptr<KirinoMMTApplicationDirectorySnapshot,
                                  decltype(&kirino_mmt_application_directory_snapshot_release)>;
using Cache = std::unique_ptr<KirinoMMTApplicationDirectoryCache,
                              decltype(&kirino_mmt_application_directory_cache_release)>;

struct Node {
  uint16_t tag;
  std::string_view path;
};

struct Item {
  uint32_t id;
  std::string_view name, mime, body;
};

struct Mpu {
  uint32_t id;
  uint16_t node;
  std::vector<Item> items;
};

Bytes index(const Mpu &mpu) {
  Bytes out;
  append_u16(out, mpu.items.size());
  for (const auto &item : mpu.items)
    index_record(out, item.id, item.name, item.mime, item.body);
  return out;
}

struct Fixture {
  Input input;
  Data data;
  uint32_t dt_sequence = 1, unit_sequence = 1;

  Fixture(KirinoMMTApplicationLimits limits = {}) : data(create(limits)) {
    attach_type1(input, data);
  }

  KirinoMMTApplicationResourceScope catalogue(std::initializer_list<Node> nodes,
                                              const std::vector<Mpu> &mpus, uint8_t version = 3) {
    Bytes dd;
    string8(dd, base_directory);
    dd.push_back(nodes.size());
    for (const auto &node : nodes) {
      append_u16(dd, node.tag);
      dd.push_back(1);
      string8(dd, node.path);
      append_u16(dd, 0);
    }
    Bytes dm;
    append_u32(dm, 9);
    append_u16(dm, data_tag);
    append_u32(dm, download_id);
    dm.push_back(mpus.size());
    for (const auto &mpu : mpus) {
      size_t bytes = index(mpu).size();
      for (const auto &item : mpu.items)
        bytes += item.body.size();
      management(dm, mpu.id, bytes);
      dm[dm.size() - 2] = uint8_t(mpu.node >> 8);
      dm.back() = uint8_t(mpu.node);
    }
    dm.push_back(0);
    auto wire = signal(dt_sequence++, dtm(0xa3, dd, version), dt_packet);
    append(wire, signal(dt_sequence++, dtm(0xa4, dm, version), dt_packet));
    input.feed(std::move(wire));
    return view(await_directory(data)).baseline.directories[0].scope;
  }

  void send_index(const Mpu &mpu) {
    input.feed(data_unit(data_packet, unit_sequence++, mpu.id, 0, index(mpu)));
  }

  void send(const Mpu &mpu, size_t item) {
    input.feed(data_unit(data_packet, unit_sequence++, mpu.id, mpu.items[item].id,
                         bytes(mpu.items[item].body)));
  }
};

struct Query {
  KirinoMMTApplicationResourceStatus status;
  Directory directory{nullptr, kirino_mmt_application_directory_snapshot_release};

  const KirinoMMTApplicationDirectorySnapshotView &value() const {
    return *kirino_mmt_application_directory_snapshot_view(directory.get());
  }
};

Query query(Data &data, const KirinoMMTApplicationResourceScope &scope, std::string_view prefix) {
  KirinoMMTApplicationDirectoryResult result{};
  CHECK_EQ(kirino_mmt_application_data_directory(data.get(), &scope,
                                                 reinterpret_cast<const uint8_t *>(prefix.data()),
                                                 prefix.size(), &result),
           KIRINO_OK);
  return {result.status,
          Directory(result.directory, kirino_mmt_application_directory_snapshot_release)};
}

Cache cache(Data &data, const KirinoMMTApplicationResourceScope &scope, std::string_view prefix,
            KirinoMMTApplicationResourceStatus *status = nullptr) {
  KirinoMMTApplicationDirectoryCacheResult result{};
  CHECK_EQ(kirino_mmt_application_data_cache_directory(
               data.get(), &scope, reinterpret_cast<const uint8_t *>(prefix.data()), prefix.size(),
               &result),
           KIRINO_OK);
  if (status)
    *status = result.status;
  CHECK_EQ(result.cache != nullptr, result.status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  return {result.cache, kirino_mmt_application_directory_cache_release};
}

Resource cached(Cache &owned, std::string_view path) {
  KirinoMMTApplicationResourceResult out{};
  CHECK_EQ(kirino_mmt_application_directory_cache_resource(
               owned.get(), reinterpret_cast<const uint8_t *>(path.data()), path.size(), &out),
           KIRINO_OK);
  CHECK_EQ(out.status, KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  return {out.resource, kirino_mmt_application_resource_release};
}

void a_directory_waits_for_its_whole_manifest_and_all_bodies() {
  Fixture f;
  const Mpu page{1, 1, {{1, "index.html", "text/html", html}, {2, "theme.css", "text/css", css}}};
  const auto scope = f.catalogue({{1, "ui/"}}, {page});
  auto waiting_index = query(f.data, scope, "ui/");
  CHECK_EQ(waiting_index.status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  CHECK(!waiting_index.value().membership_complete);
  CHECK_EQ(waiting_index.value().file_count, 0u);
  f.send_index(page);
  f.send(page, 0);
  await_resource_update([&] { return query(f.data, scope, "ui/").value().received_count == 1; });
  const auto partial = query(f.data, scope, "ui/");
  CHECK(partial.value().membership_complete);
  CHECK_EQ(partial.value().file_count, 2u);
  CHECK_EQ(partial.status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  KirinoMMTApplicationResourceStatus status{};
  CHECK(!cache(f.data, scope, "ui/", &status));
  CHECK_EQ(status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  f.send(page, 1);
  auto complete = await_resource_update([&] { return cache(f.data, scope, "ui/"); });
  const auto *manifest = kirino_mmt_application_directory_cache_snapshot(complete.get());
  const auto &v = *kirino_mmt_application_directory_snapshot_view(manifest);
  CHECK_EQ(v.file_count, 2u);
  CHECK_EQ(v.received_count, 2u);
  CHECK_EQ(string(v.files[0].path), "ui/index.html");
  CHECK_EQ(string(v.files[1].path), "ui/theme.css");
  CHECK(kirino_mmt_application_data_is_directory_current(f.data.get(), manifest));
  CHECK_EQ(
      string(kirino_mmt_application_resource_view(cached(complete, "ui/INDEX.HTML").get())->body),
      html);
  CHECK_EQ(partial.value().received_count, 1u);
  CHECK_EQ(waiting_index.value().file_count, 0u);
}

void prefixes_close_independently_and_empty_is_not_absent() {
  Fixture f;
  const Mpu main{1, 1, {{1, "index.html", "text/html", html}}};
  const Mpu nested{2, 2, {{1, "theme.css", "text/css", css}}};
  const Mpu other{3, 3, {{1, "other.txt", "text/plain", "unreceived"}}};
  const auto scope = f.catalogue({{1, "ui/"}, {2, "ui/nested/"}, {3, "uix/"}, {4, "empty/"}},
                                 {main, nested, other});
  f.send_index(main);
  f.send(main, 0);
  await_resource_update([&] { return query(f.data, scope, "ui/").value().received_count == 1; });
  CHECK(!query(f.data, scope, "ui/").value().membership_complete);
  CHECK_EQ(query(f.data, scope, "empty/").status, KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  auto empty = cache(f.data, scope, "empty/");
  CHECK(empty);
  CHECK_EQ(kirino_mmt_application_directory_snapshot_view(
               kirino_mmt_application_directory_cache_snapshot(empty.get()))
               ->file_count,
           0u);
  CHECK_EQ(query(f.data, scope, "missing/").status, KIRINO_MMT_APPLICATION_RESOURCE_ABSENT);
  f.send_index(nested);
  f.send(nested, 0);
  auto target = await_resource_update([&] { return cache(f.data, scope, "ui/"); });
  CHECK_EQ(kirino_mmt_application_directory_snapshot_view(
               kirino_mmt_application_directory_cache_snapshot(target.get()))
               ->file_count,
           2u);
  CHECK_EQ(query(f.data, scope, "uix/").status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  CHECK_EQ(query(f.data, scope, "").status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  CHECK_EQ(query(f.data, scope, "./").value().prefix.size, 0u);
  const auto *proof = kirino_mmt_application_directory_cache_snapshot(target.get());
  const auto revision = kirino_mmt_application_directory_snapshot_view(proof)->revision;
  f.send_index(other);
  f.send(other, 0);
  await_resource_update(
      [&] { return query(f.data, scope, "").status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE; });
  CHECK(query(f.data, scope, "").value().revision > revision);
  CHECK(kirino_mmt_application_data_is_directory_current(f.data.get(), proof));
}

void an_implicit_parent_exists_without_its_own_node() {
  Fixture f;
  const Mpu nested{1, 1, {{1, "index.html", "text/html", html}}};
  const auto scope = f.catalogue({{1, "a/b/"}}, {nested});
  CHECK_EQ(query(f.data, scope, "a/").status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  CHECK_EQ(query(f.data, scope, "b/").status, KIRINO_MMT_APPLICATION_RESOURCE_ABSENT);
  f.send_index(nested);
  f.send(nested, 0);
  CHECK(await_resource_update([&] { return cache(f.data, scope, "a/"); }));
  for (const auto prefix :
       {"a", "/a/", "a//", "a/../", "a/./", "a/?x/", "a/#x/", "a\\b/", "a:b/"}) {
    KirinoMMTApplicationDirectoryResult result{};
    CHECK_EQ(kirino_mmt_application_data_directory(f.data.get(), &scope,
                                                   reinterpret_cast<const uint8_t *>(prefix),
                                                   std::string_view(prefix).size(), &result),
             KIRINO_INVALID_DATA);
    CHECK(!result.directory);
  }
}

void cache_receipts_expire_but_owned_bytes_survive() {
  Fixture f;
  const Mpu first{1, 1, {{1, "index.html", "text/html", html}}};
  auto scope = f.catalogue({{1, "ui/"}}, {first});
  f.send_index(first);
  f.send(first, 0);
  auto owned = await_resource_update([&] { return cache(f.data, scope, "ui/"); });
  auto resource = cached(owned, "ui/index.html");
  auto *receipt = const_cast<KirinoMMTApplicationDirectorySnapshot *>(
      kirino_mmt_application_directory_cache_snapshot(owned.get()));
  kirino_mmt_application_directory_snapshot_retain(receipt);
  Directory proof(receipt, kirino_mmt_application_directory_snapshot_release);
  auto foreign = scope;
  ++foreign.service.value;
  CHECK_EQ(query(f.data, foreign, "ui/").status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  foreign = scope;
  ++foreign.dt_incarnation;
  CHECK_EQ(query(f.data, foreign, "ui/").status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  foreign = scope;
  ++foreign.observation.acquisition_epoch;
  CHECK_EQ(query(f.data, foreign, "ui/").status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  const Mpu replacement{2, 1, {{1, "index.html", "text/html", "replacement"}}};
  const auto next = f.catalogue({{1, "ui/"}}, {replacement}, 4);
  CHECK(next.directory_incarnation != scope.directory_incarnation);
  CHECK(!kirino_mmt_application_data_is_directory_current(f.data.get(), proof.get()));
  CHECK_EQ(query(f.data, scope, "ui/").status, KIRINO_MMT_APPLICATION_RESOURCE_STALE);
  owned.reset();
  CHECK_EQ(string(kirino_mmt_application_resource_view(resource.get())->body), html);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(f.input.analysis.get(), nullptr, {}),
           KIRINO_OK);
  CHECK(!kirino_mmt_application_data_is_directory_current(f.data.get(), proof.get()));
}

void releasing_a_retired_cache_frees_its_bodies_but_receipt_does_not_pin_them() {
  Fixture f({4, 64 * 1024, 4000});
  const std::string a(3000, 'a'), b(3000, 'b');
  const Mpu first{1, 1, {{1, "index.html", "text/html", a}}};
  const auto scope = f.catalogue({{1, "ui/"}}, {first});
  f.send_index(first);
  f.send(first, 0);
  auto owned = await_resource_update([&] { return cache(f.data, scope, "ui/"); });
  auto second_owner = cache(f.data, scope, "ui/");
  CHECK(second_owner);
  auto *receipt = const_cast<KirinoMMTApplicationDirectorySnapshot *>(
      kirino_mmt_application_directory_cache_snapshot(owned.get()));
  kirino_mmt_application_directory_snapshot_retain(receipt);
  Directory proof(receipt, kirino_mmt_application_directory_snapshot_release);
  const Mpu replacement{2, 1, {{1, "index.html", "text/html", b}}};
  const auto next = f.catalogue({{1, "ui/"}}, {replacement}, 4);
  f.send_index(replacement);
  f.send(replacement, 0);
  await_resource_update(
      [&] { return query(f.data, next, "ui/").status == KIRINO_MMT_APPLICATION_RESOURCE_LIMITED; });
  owned.reset();
  f.send(replacement, 0);
  CHECK_EQ(query(f.data, next, "ui/").status, KIRINO_MMT_APPLICATION_RESOURCE_LIMITED);
  second_owner.reset();
  f.send(replacement, 0);
  auto complete = await_resource_update([&] { return cache(f.data, next, "ui/"); });
  CHECK_EQ(
      string(kirino_mmt_application_resource_view(cached(complete, "ui/index.html").get())->body),
      b);
  CHECK_EQ(kirino_mmt_application_directory_snapshot_view(proof.get())->file_count, 1u);
}

void copied_metadata_and_failed_cache_reservations_remain_bounded() {
  Fixture f({2, 32 * 1024, 4000});
  const std::string first(3000, 'a'), next(3000, 'b');
  const Mpu page{1, 1, {{1, "index.html", "text/html", first}}};
  const auto scope = f.catalogue({{1, "ui/"}}, {page});
  f.send_index(page);
  f.send(page, 0);
  auto complete = await_resource_update([&] { return cache(f.data, scope, "ui/"); });
  auto *proof = kirino_mmt_application_directory_cache_snapshot(complete.get());
  using Copy = std::unique_ptr<KirinoInformationBytes, decltype(&kirino_information_bytes_release)>;
  std::vector<Copy> copied;
  for (size_t i = 0; i < 128; ++i) {
    KirinoInformationBytes *lease = nullptr;
    const auto status =
        kirino_mmt_application_directory_snapshot_reserve_copied_bytes(proof, 2048, &lease);
    if (status == KIRINO_LIMIT) {
      CHECK(!lease);
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    copied.emplace_back(lease, kirino_information_bytes_release);
  }
  CHECK(!copied.empty() && copied.size() < 128);
  copied.clear();
  KirinoInformationBytes *overflow = nullptr;
  CHECK_EQ(
      kirino_mmt_application_directory_snapshot_reserve_copied_bytes(proof, SIZE_MAX, &overflow),
      KIRINO_LIMIT);
  CHECK(!overflow);
  std::vector<Directory> held;
  for (size_t i = 0; i < 128; ++i) {
    KirinoMMTApplicationDirectoryResult result{};
    const auto status =
        kirino_mmt_application_data_directory(f.data.get(), &scope, nullptr, 0, &result);
    if (status == KIRINO_LIMIT) {
      CHECK(!result.directory);
      break;
    }
    CHECK_EQ(status, KIRINO_OK);
    held.emplace_back(result.directory, kirino_mmt_application_directory_snapshot_release);
  }
  CHECK(!held.empty() && held.size() < 128);
  KirinoMMTApplicationDirectoryCacheResult refused{};
  CHECK_EQ(kirino_mmt_application_data_cache_directory(f.data.get(), &scope, nullptr, 0, &refused),
           KIRINO_LIMIT);
  CHECK(!refused.cache);
  held.clear();
  CHECK(cache(f.data, scope, "ui/"));
  complete.reset();
  const Mpu replacement{2, 1, {{1, "index.html", "text/html", next}}};
  const auto current = f.catalogue({{1, "ui/"}}, {replacement}, 4);
  f.send_index(replacement);
  f.send(replacement, 0);
  CHECK(await_resource_update([&] { return cache(f.data, current, "ui/"); }));
}

void a_cache_does_not_pin_unrelated_files_from_the_same_version() {
  Fixture f({4, 64 * 1024, 4000});
  const std::string large(3000, 'a');
  const Mpu main{1, 1, {{1, "index.html", "text/html", html}}};
  const Mpu other{2, 2, {{1, "other.bin", "application/octet-stream", large}}};
  const auto scope = f.catalogue({{1, "ui/"}, {2, "other/"}}, {main, other});
  f.send_index(main);
  f.send(main, 0);
  f.send_index(other);
  f.send(other, 0);
  await_resource_update(
      [&] { return query(f.data, scope, "").status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE; });
  auto retained = cache(f.data, scope, "ui/");
  CHECK(retained);
  const Mpu replacement{3, 1, {{1, "index.html", "text/html", large}}};
  const auto current = f.catalogue({{1, "ui/"}}, {replacement}, 4);
  f.send_index(replacement);
  f.send(replacement, 0);
  CHECK(await_resource_update([&] { return cache(f.data, current, "ui/"); }));
  CHECK_EQ(
      string(kirino_mmt_application_resource_view(cached(retained, "ui/index.html").get())->body),
      html);
}

void empty_indices_and_zero_byte_files_are_valid_completions() {
  Fixture f;
  const Mpu empty{1, 1, {}};
  const Mpu zero{2, 2, {{1, "empty.txt", "text/plain", ""}}};
  const auto scope = f.catalogue({{1, "empty/"}, {2, "zero/"}}, {empty, zero});
  CHECK_EQ(query(f.data, scope, "empty/").status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  f.send_index(empty);
  CHECK(await_resource_update([&] { return cache(f.data, scope, "empty/"); }));
  f.send_index(zero);
  await_resource_update([&] { return query(f.data, scope, "zero/").value().membership_complete; });
  CHECK_EQ(query(f.data, scope, "zero/").status, KIRINO_MMT_APPLICATION_RESOURCE_PENDING);
  f.send(zero, 0);
  auto complete = await_resource_update([&] { return cache(f.data, scope, "zero/"); });
  CHECK_EQ(
      kirino_mmt_application_resource_view(cached(complete, "zero/empty.txt").get())->body.size,
      0u);
}

void a_pinned_snapshot_can_store_its_old_version_after_detach() {
  Fixture f;
  const Mpu page{1, 1, {{1, "index.html", "text/html", html}}};
  const auto scope = f.catalogue({{1, "ui/"}}, {page});
  f.send_index(page);
  f.send(page, 0);
  await_resource_update([&] {
    return query(f.data, scope, "ui/").status == KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE;
  });
  KirinoMMTApplicationSnapshot *snapshot = nullptr;
  CHECK_EQ(kirino_mmt_application_data_snapshot(f.data.get(), &snapshot), KIRINO_OK);
  CHECK_EQ(kirino_analysis_set_mmt_application_data(f.input.analysis.get(), nullptr, {}),
           KIRINO_OK);
  KirinoMMTApplicationDirectoryResult result{};
  const uint8_t prefix[] = "ui/";
  CHECK_EQ(kirino_mmt_application_snapshot_directory(snapshot, &scope, prefix, 3, &result),
           KIRINO_OK);
  Directory metadata(result.directory, kirino_mmt_application_directory_snapshot_release);
  CHECK_EQ(result.status, KIRINO_MMT_APPLICATION_RESOURCE_AVAILABLE);
  KirinoMMTApplicationDirectoryCacheResult stored{};
  CHECK_EQ(kirino_mmt_application_snapshot_cache_directory(snapshot, &scope, prefix, 3, &stored),
           KIRINO_OK);
  Cache retained(stored.cache, kirino_mmt_application_directory_cache_release);
  CHECK(retained);
  kirino_mmt_application_snapshot_release(snapshot);
  CHECK(!kirino_mmt_application_data_is_directory_current(f.data.get(), metadata.get()));
  CHECK_EQ(
      string(kirino_mmt_application_resource_view(cached(retained, "ui/index.html").get())->body),
      html);
}
} // namespace

int main() {
  try {
    a_directory_waits_for_its_whole_manifest_and_all_bodies();
    prefixes_close_independently_and_empty_is_not_absent();
    an_implicit_parent_exists_without_its_own_node();
    cache_receipts_expire_but_owned_bytes_survive();
    releasing_a_retired_cache_frees_its_bodies_but_receipt_does_not_pin_them();
    copied_metadata_and_failed_cache_reservations_remain_bounded();
    a_cache_does_not_pin_unrelated_files_from_the_same_version();
    empty_indices_and_zero_byte_files_are_valid_completions();
    a_pinned_snapshot_can_store_its_old_version_after_detach();
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
