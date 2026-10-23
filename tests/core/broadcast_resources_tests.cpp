// SPDX-License-Identifier: MPL-2.0
#include "broadcast/collector.hpp"
#include "broadcast/limits.hpp"
#include "broadcast/module_resources.hpp"
#include "broadcast_fixture.hpp"
#include "carousel_fixture.hpp"
#include "si/si_work.hpp"
#include "si_fixture.hpp"
#include <iostream>
#include <zlib.h>
using namespace kirino::broadcast;
using namespace si_test;

static std::vector<std::byte> wire(std::string_view value) {
  std::vector<std::byte> out;
  for (auto c : value)
    out.push_back(std::byte(uint8_t(c)));
  return out;
}

static std::shared_ptr<CompletedModule> completed(std::vector<std::byte> bytes,
                                                  std::shared_ptr<BroadcastBudget> budget) {
  auto out = std::make_shared<CompletedModule>();
  out->lease = budget->reserve(sizeof(CompletedModule) + 128 + bytes.capacity());
  out->info.module_size = bytes.size();
  out->wire = std::move(bytes);
  return out;
}

static void publication_counts_module_metadata_deep_copy() {
  using namespace kirino::analysis;
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto module = completed(wire("body"), budget);
  module->info.descriptor_bytes = wire("descriptor");
  module->info.declared_type = "text/plain; charset=utf-8; note=brief";
  module->info.declared_name = "index";
  const auto before = work_counts;
  auto result = build_resources(module, *budget, normalize_limits({}));
  CHECK(result.content);
  CHECK_EQ(result.content->metadata->resources.size(), 1);
  CHECK_EQ(result.content->metadata->resources[0].content_type_parameters.size(), 2);
  CHECK_EQ(work_counts.module_metadata_copy_bytes - before.module_metadata_copy_bytes,
           sizeof(ModuleInfo) + 10 + 37 + 5);
  CHECK_EQ(work_counts.module_metadata_copies - before.module_metadata_copies, 1);
}

static void mime_and_inflate_baseline() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto limits = normalize_limits({});
  auto bytes = wire("Content-Type: multipart/mixed; "
                    "boundary=\"p;art\"\r\n\r\n--p;art\r\nContent-Location:\r\nContent-Type: "
                    "text/plain; note=\"semi; \\\"quoted\\\"\"\r\n\r\nbody\r\n--p;art--\r\n");
  auto module = completed(bytes, budget);
  auto result = build_resources(module, *budget, limits);
  CHECK(result.content);
  CHECK_EQ(result.content->metadata->resources.size(), 1);
  CHECK(result.content->metadata->resources[0].content_location);
  CHECK(result.content->metadata->resources[0].content_location->empty());
  CHECK_EQ(result.content->metadata->resources[0].content_type_parameters[0].second,
           "semi; \"quoted\"");
  CHECK_EQ(std::string(reinterpret_cast<const char *>(result.content->body(0).data()),
                       result.content->body(0).size()),
           "body");
  CHECK_EQ(result.content->body(0).data(),
           module->wire.data() + result.content->metadata->resources[0].offset);
  auto count = compressBound(bytes.size());
  std::vector<std::byte> compressed(count);
  CHECK_EQ(compress(reinterpret_cast<Bytef *>(compressed.data()), &count,
                    reinterpret_cast<const Bytef *>(bytes.data()), bytes.size()),
           Z_OK);
  compressed.resize(count);
  auto zipped = completed(compressed, budget);
  zipped->compression = ModuleCompression{0, uint32_t(bytes.size())};
  auto decoded = build_resources(zipped, *budget, limits);
  CHECK(decoded.content);
  CHECK(decoded.content->expanded);
  CHECK_EQ(decoded.content->body(0).size(), 4);
  CHECK_EQ(decoded.content->body(0).data(),
           decoded.content->bytes.data() + decoded.content->metadata->resources[0].offset);
  auto wrong_size = completed(compressed, budget);
  wrong_size->compression = ModuleCompression{0, uint32_t(bytes.size() + 1)};
  CHECK(!build_resources(wrong_size, *budget, limits).content);
  auto trailing = compressed;
  trailing.push_back(std::byte{0});
  auto trailing_module = completed(std::move(trailing), budget);
  trailing_module->compression = ModuleCompression{0, uint32_t(bytes.size())};
  CHECK(!build_resources(trailing_module, *budget, limits).content);
  auto unknown_method = completed(compressed, budget);
  unknown_method->compression = ModuleCompression{7, uint32_t(bytes.size())};
  CHECK_EQ(build_resources(unknown_method, *budget, limits).status,
           ResourceBuildStatus::unsupported);
  auto missing_close =
      completed(wire("Content-Type: multipart/mixed; "
                     "boundary=x\r\n\r\n--x\r\nContent-Location: a\r\n\r\nbody\r\n"),
                budget);
  CHECK(!build_resources(missing_close, *budget, limits).content);
  auto opaque = build_resources(completed(wire("raw"), budget), *budget, limits);
  CHECK(opaque.content);
  CHECK_EQ(opaque.status, ResourceBuildStatus::opaque);
  CHECK(!opaque.content->metadata->resources[0].content_location);
  auto empty =
      build_resources(completed(wire("Content-Type: text/plain\r\n\r\n"), budget), *budget, limits);
  CHECK(empty.content);
  CHECK(empty.content->body(0).empty());
  module.reset();
  CHECK_EQ(result.content->body(0).size(), 4);
}

static std::vector<std::byte> zipped_bytes(std::span<const std::byte> bytes) {
  auto count = compressBound(bytes.size());
  std::vector<std::byte> out(count);
  CHECK_EQ(compress(reinterpret_cast<Bytef *>(out.data()), &count,
                    reinterpret_cast<const Bytef *>(bytes.data()), bytes.size()),
           Z_OK);
  out.resize(count);
  return out;
}

static void compressed_module_is_exact_and_bounded() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto limits = normalize_limits({});
  auto original = wire("Content-Type: text/plain\r\n\r\nbody");
  auto compressed = zipped_bytes(original);
  auto build = [&](std::vector<std::byte> bytes, uint8_t method, uint32_t declared) {
    auto module = completed(std::move(bytes), budget);
    module->compression = ModuleCompression{method, declared};
    return build_resources(module, *budget, limits);
  };
  CHECK(build(compressed, 0, original.size()).content);
  CHECK(!build(compressed, 0, original.size() - 1).content);
  CHECK(!build(compressed, 0, original.size() + 1).content);
  auto truncated = compressed;
  truncated.pop_back();
  CHECK(!build(truncated, 0, original.size()).content);
  auto trailing = compressed;
  trailing.push_back(std::byte{0});
  CHECK(!build(trailing, 0, original.size()).content);
  CHECK_EQ(build(compressed, 7, original.size()).status, ResourceBuildStatus::unsupported);
  CHECK_EQ(build(compressed, 0xff, original.size()).status, ResourceBuildStatus::unsupported);
  CHECK_EQ(build(compressed, 0, 4 * 1024 * 1024 + 1).status,
           ResourceBuildStatus::capacity_exceeded);
  std::vector<std::byte> large(4 * 1024 * 1024, std::byte{'x'});
  auto exact = build(zipped_bytes(large), 0, large.size());
  CHECK(exact.content);
  CHECK_EQ(exact.content->body(0).size(), large.size());
  CHECK_EQ(exact.content->body(0).data(), exact.content->expanded->bytes.data());
  z_stream dictionary_stream{};
  CHECK_EQ(deflateInit(&dictionary_stream, Z_DEFAULT_COMPRESSION), Z_OK);
  auto dictionary = wire("Content-Type: text/plain");
  CHECK_EQ(deflateSetDictionary(&dictionary_stream,
                                reinterpret_cast<const Bytef *>(dictionary.data()),
                                dictionary.size()),
           Z_OK);
  std::vector<std::byte> dictionary_output(1024);
  dictionary_stream.next_in = reinterpret_cast<Bytef *>(original.data());
  dictionary_stream.avail_in = original.size();
  dictionary_stream.next_out = reinterpret_cast<Bytef *>(dictionary_output.data());
  dictionary_stream.avail_out = dictionary_output.size();
  CHECK_EQ(deflate(&dictionary_stream, Z_FINISH), Z_STREAM_END);
  dictionary_output.resize(dictionary_stream.total_out);
  CHECK_EQ(deflateEnd(&dictionary_stream), Z_OK);
  CHECK(!build(dictionary_output, 0, original.size()).content);
}

static std::string nested_entity(size_t depth) {
  if (!depth)
    return "Content-Location: leaf\r\nContent-Type: text/plain\r\n\r\nx";
  auto boundary = "part" + std::to_string(depth);
  return "Content-Location: node\r\nContent-Type: multipart/mixed; boundary=" + boundary +
         "\r\n\r\n--" + boundary + "\r\n" + nested_entity(depth - 1) + "\r\n--" + boundary +
         "--\r\n";
}

static void multipart_is_transactional() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto limits = normalize_limits({});
  auto build = [&](std::string_view bytes) {
    return build_resources(completed(wire(bytes), budget), *budget, limits);
  };
  auto nested = build(nested_entity(8));
  CHECK(nested.content);
  CHECK_EQ(nested.content->body(0).size(), 1);
  auto too_deep = build(nested_entity(9));
  CHECK_EQ(too_deep.status, ResourceBuildStatus::capacity_exceeded);
  CHECK(!too_deep.content);
  CHECK_EQ(too_deep.reason, CarouselDiagnosticReason::entity_depth_limit);
  auto duplicate = build("Content-Type: multipart/mixed; "
                         "boundary=p\r\n\r\n--p\r\nContent-Location: ../same\r\nContent-Type: "
                         "text/plain\r\n\r\n\r\n--p\r\nContent-Location: ../same\r\nContent-Type: "
                         "text/plain\r\n\r\ntwo\r\n--p--\r\n");
  CHECK(duplicate.content);
  CHECK_EQ(duplicate.content->metadata->resources.size(), 2);
  CHECK_EQ(duplicate.content->metadata->locator_index.at("../same").size(), 2);
  CHECK(duplicate.content->body(0).empty());
  CHECK_EQ(duplicate.content->body(1).size(), 3);
  auto similar = build("Content-Type: multipart/mixed; "
                       "boundary=p\r\n\r\n--p\r\nContent-Location: a\r\nContent-Type: "
                       "text/plain\r\n\r\none\r\n--pX\r\nbody\r\n--p--\r\n");
  CHECK(similar.content);
  CHECK_EQ(std::string(reinterpret_cast<const char *>(similar.content->body(0).data()),
                       similar.content->body(0).size()),
           "one\r\n--pX\r\nbody");
  auto missing_type =
      build("Content-Type: multipart/mixed; "
            "boundary=p\r\n\r\n--p\r\nContent-Location: a\r\n\r\nbody\r\n--p--\r\n");
  CHECK_EQ(missing_type.status, ResourceBuildStatus::malformed);
  CHECK(!missing_type.content);
  auto missing_location =
      build("Content-Type: multipart/mixed; boundary=p\r\n\r\n--p\r\nContent-Type: "
            "text/plain\r\n\r\nbody\r\n--p--\r\n");
  CHECK_EQ(missing_location.status, ResourceBuildStatus::malformed);
  CHECK(!missing_location.content);
  auto broken = build("Content-Type: text/plain\r\nbody");
  CHECK_EQ(broken.status, ResourceBuildStatus::malformed);
  CHECK(!broken.content);
  auto direct = completed(wire("Content-Type: text/plain\r\nbody"), budget);
  direct->info.declared_type = "TEXT/PLAIN; charset=utf-8";
  direct->info.declared_name = "../direct";
  auto mapped = build_resources(direct, *budget, limits);
  CHECK(mapped.content);
  CHECK_EQ(mapped.content->metadata->resources[0].mapping, ResourceMapping::direct);
  CHECK_EQ(mapped.content->metadata->resources[0].content_type,
           std::optional<std::string>("text/plain"));
  CHECK_EQ(mapped.content->body(0).data(), direct->wire.data());
  CHECK_EQ(mapped.content->body(0).size(), direct->wire.size());
  std::string many = "Content-Type: multipart/mixed; boundary=p\r\n\r\n";
  for (size_t i = 0; i < 1024; ++i)
    many += "--p\r\nContent-Location: a\r\nContent-Type: text/plain\r\n\r\nx\r\n";
  auto at_limit = build(many + "--p--\r\n");
  CHECK(at_limit.content);
  CHECK_EQ(at_limit.content->metadata->resources.size(), 1024);
  many += "--p\r\nContent-Location: b\r\nContent-Type: "
          "text/plain\r\n\r\nx\r\n--p--\r\n";
  auto over_limit = build(many);
  CHECK_EQ(over_limit.status, ResourceBuildStatus::capacity_exceeded);
  CHECK(!over_limit.content);
}

static void metadata_does_not_pin_body() {
  auto budget = std::make_shared<BroadcastBudget>(64 * 1024 * 1024, 128);
  auto module = completed(std::vector<std::byte>(1024 * 1024, std::byte{'x'}), budget);
  module->info.declared_name = "../metadata-only";
  auto built = build_resources(module, *budget, normalize_limits({}));
  CHECK(built.content);
  auto metadata = built.content->metadata;
  CHECK(metadata);
  std::weak_ptr<const CompletedModule> body = module;
  auto retained = budget->retained_bytes();
  module.reset();
  built.content.reset();
  CHECK(body.expired());
  CHECK(budget->retained_bytes() < retained - 512 * 1024);
  CHECK_EQ(metadata->resources[0].length, 1024 * 1024);
  CHECK_EQ(metadata->info.declared_name, std::optional<std::string>("../metadata-only"));
}

static void collector_publishes_resources_atomically() {
  using namespace broadcast_test;
  auto a = analysis();
  auto b = collector();
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, data_pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  process(b.get());
  auto payload = wire("Content-Location: ../a\r\nContent-Type: text/plain\r\n\r\none");
  auto add = [](Input &input, const std::vector<std::byte> &section) {
    Bytes bytes;
    for (auto value : section)
      bytes.push_back(std::to_integer<uint8_t>(value));
    input.add(0x150, bytes);
  };
  Input data;
  add(data, carousel_test::dii(payload, payload.size()));
  add(data, carousel_test::ddb(0, payload, 1, 0));
  feed(a.get(), data, headers.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).resources.state, KIRINO_ACQUISITION_AVAILABLE);
  CHECK_EQ(b->published_resource_count, 1);
  CHECK_EQ(b->carousels.begin()->second.resources.size(), 1);
  auto published = b->carousels.begin()->second.resources.begin()->second;
  CHECK(published->outcome.content);
  CHECK_EQ(published->outcome.content->metadata->locator_index.at("../a")[0], 0);
  auto replacement_payload = wire("raw");
  std::vector<std::byte> descriptor{std::byte{0xc2}, std::byte{5}, std::byte{0xff}};
  carousel_test::put32(descriptor, 3);
  Input replacement;
  replacement.cc[0x150] = 2;
  add(replacement, carousel_test::dii(replacement_payload, 3, 2, descriptor));
  add(replacement, carousel_test::ddb(0, replacement_payload, 2, 0));
  feed(a.get(), replacement, headers.bytes.size() + data.bytes.size());
  process(b.get());
  CHECK_EQ(query(b.get()).resources.state, KIRINO_ACQUISITION_UNSUPPORTED);
  CHECK_EQ(b->published_resource_count, 0);
  CHECK_EQ(b->carousels.begin()->second.counts.ready, 0);
  CHECK_EQ(b->carousels.begin()->second.counts.unsupported, 1);
  size_t resources = 0, ready = 0, unsupported = 0, invalid = 0, limited = 0;
  for (const auto &[key, entry] : b->carousels) {
    (void)key;
    size_t entry_resources = 0;
    for (const auto &[id, item] : entry.resources) {
      (void)id;
      entry_resources += item->resource_count();
      switch (item->outcome.status) {
      case ResourceBuildStatus::available:
      case ResourceBuildStatus::opaque:
        ++ready;
        break;
      case ResourceBuildStatus::unsupported:
        ++unsupported;
        break;
      case ResourceBuildStatus::malformed:
        ++invalid;
        break;
      case ResourceBuildStatus::capacity_exceeded:
        ++limited;
        break;
      }
    }
    CHECK_EQ(entry_resources, entry.counts.resources);
    resources += entry_resources;
  }
  CHECK_EQ(resources, b->published_resource_count);
  CHECK_EQ(ready, 0);
  CHECK_EQ(unsupported, 1);
  CHECK_EQ(invalid, 0);
  CHECK_EQ(limited, 0);
  a.reset();
  b.reset();
  CHECK_EQ(published->outcome.content->body(0).size(), 3);
}

static void processor_limit_invalidates_publication() {
  using namespace broadcast_test;
  auto a = analysis();
  KirinoBroadcastLimits limits{};
  limits.max_metadata_bytes = 1;
  auto b = collector(&limits);
  attach(a.get(), b.get(), KIRINO_BROADCAST_CATALOG | KIRINO_BROADCAST_RESOURCES);
  Input headers;
  headers.add(0, pat());
  headers.add(0x100, data_pmt());
  headers.add(0x11, sdt());
  headers.add(0x24, bit());
  feed(a.get(), headers);
  CHECK_EQ(kirino_broadcast_process(b.get(), 0), KIRINO_LIMIT);
  CHECK_EQ(query(b.get()).resources.state, KIRINO_ACQUISITION_STALE);
  CHECK(query(b.get()).resources.reasons & KIRINO_ACQUISITION_REASON_LIMIT);
  KirinoAcquisitionSummary si{};
  CHECK_EQ(kirino_analysis_query(a.get(), &si), KIRINO_OK);
  CHECK_EQ(si.pmt.state, KIRINO_ACQUISITION_AVAILABLE);
}

int main() {
  try {
    publication_counts_module_metadata_deep_copy();
    processor_limit_invalidates_publication();
    collector_publishes_resources_atomically();
    metadata_does_not_pin_body();
    mime_and_inflate_baseline();
    compressed_module_is_exact_and_bounded();
    multipart_is_transactional();
    std::cout << "broadcast resources baseline passed; zlib " << zlibVersion() << '\n';
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
