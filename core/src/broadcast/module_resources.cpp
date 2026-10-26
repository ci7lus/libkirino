// SPDX-License-Identifier: MPL-2.0
#include "module_resources.hpp"
#include "api/monotonic_id.hpp"
#include "si/detail/storage_cost.hpp"
#include "si/si_work.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <set>
#include <zlib.h>

namespace kirino::broadcast {
namespace {
std::atomic<uint64_t> next_metadata_revision{1};

static uint8_t u8(std::byte value) { return std::to_integer<uint8_t>(value); }

static size_t saturated_add(size_t a, size_t b) { return b > SIZE_MAX - a ? SIZE_MAX : a + b; }

static CarouselCapacityEvidence capacity_evidence(size_t a, size_t b, size_t c) {
  return {a, b, c};
}

std::string trim(std::string value) {
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
    value.pop_back();
  std::size_t start = 0;
  while (start < value.size() && (value[start] == ' ' || value[start] == '\t'))
    ++start;
  return value.substr(start);
}

std::string lower_ascii(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return value;
}

bool parse_content_type(std::string_view value, std::string &type,
                        std::vector<std::pair<std::string, std::string>> &parameters,
                        std::size_t &metadata_budget, bool &capacity_exceeded,
                        std::size_t &capacity_required) {
  std::set<std::string> parameter_names;
  std::size_t pos = 0;
  const auto skip_space = [&] {
    while (pos < value.size() && (value[pos] == ' ' || value[pos] == '\t'))
      ++pos;
  };
  const auto token_char = [](unsigned char c) {
    return std::isalnum(c) ||
           std::string_view("!#$%&'*+-.^_`|~").find(static_cast<char>(c)) != std::string_view::npos;
  };
  skip_space();
  const auto type_start = pos;
  while (pos < value.size() && token_char(static_cast<unsigned char>(value[pos])))
    ++pos;
  if (pos == type_start || pos == value.size() || value[pos++] != '/')
    return false;
  const auto subtype_start = pos;
  while (pos < value.size() && token_char(static_cast<unsigned char>(value[pos])))
    ++pos;
  if (pos == subtype_start)
    return false;
  type = lower_ascii(std::string(value.substr(type_start, pos - type_start)));
  skip_space();
  while (pos < value.size()) {
    if (value[pos++] != ';')
      return false;
    skip_space();
    const auto key_start = pos;
    while (pos < value.size() && token_char(static_cast<unsigned char>(value[pos])))
      ++pos;
    if (pos == key_start)
      return false;
    auto key = lower_ascii(std::string(value.substr(key_start, pos - key_start)));
    skip_space();
    if (pos == value.size() || value[pos++] != '=')
      return false;
    skip_space();
    std::string parameter_value;
    if (pos < value.size() && value[pos] == '"') {
      ++pos;
      bool closed = false;
      while (pos < value.size()) {
        const char c = value[pos++];
        if (c == '"') {
          closed = true;
          break;
        }
        if (c == '\\') {
          if (pos == value.size())
            return false;
          parameter_value.push_back(value[pos++]);
        } else if (c == '\r' || c == '\n')
          return false;
        else
          parameter_value.push_back(c);
      }
      if (!closed)
        return false;
      skip_space();
      if (pos < value.size() && value[pos] != ';')
        return false;
    } else {
      const auto value_start = pos;
      while (pos < value.size() && token_char(static_cast<unsigned char>(value[pos])))
        ++pos;
      if (pos == value_start)
        return false;
      parameter_value.assign(value.substr(value_start, pos - value_start));
      skip_space();
      if (pos < value.size() && value[pos] != ';')
        return false;
    }
    if (parameter_names.contains(key))
      return false;
    if (sizeof(parameters[0]) > metadata_budget) {
      capacity_exceeded = true;
      capacity_required = sizeof(parameters[0]);
      return false;
    }
    metadata_budget -= sizeof(parameters[0]);
    const auto set_node_cost = sizeof(std::string) + 3u * sizeof(void *) + key.size();
    if (set_node_cost > metadata_budget) {
      capacity_exceeded = true;
      capacity_required = set_node_cost;
      return false;
    }
    metadata_budget -= set_node_cost;
    parameter_names.emplace(key);
    parameters.emplace_back(std::move(key), std::move(parameter_value));
  }
  return true;
}

// BML entity fields are byte-oriented and use CRLF. This parser intentionally
// retains arbitrary/unknown bodies and only interprets the headers web-bml
// uses.
BroadcastEntity parse_entity(std::span<const std::byte> bytes, const CarouselLimits &limits,
                             std::size_t &metadata_budget, std::size_t depth,
                             CarouselDiagnosticReason &capacity_reason,
                             std::optional<CarouselCapacityEvidence> &capacity,
                             std::size_t metadata_budget_limit,
                             CarouselDiagnosticReason metadata_budget_reason,
                             std::size_t base_working_bytes) {
  BroadcastEntity out;
  const auto fail_capacity = [&](CarouselDiagnosticReason reason, std::size_t observed,
                                 std::size_t projected, std::size_t limit) {
    out.status = EntityStatus::capacity_exceeded;
    if (capacity_reason == CarouselDiagnosticReason::none) {
      capacity_reason = reason;
      capacity = capacity_evidence(observed, projected, limit);
    }
  };
  const auto metadata_failure = [&](std::size_t needed) {
    const auto metadata_used =
        metadata_budget_limit - std::min(metadata_budget, metadata_budget_limit);
    if (metadata_budget_reason == CarouselDiagnosticReason::working_byte_limit) {
      const auto observed = saturated_add(base_working_bytes, metadata_used);
      fail_capacity(metadata_budget_reason, observed, saturated_add(observed, needed),
                    limits.max_working_bytes);
    } else {
      fail_capacity(metadata_budget_reason, metadata_used, saturated_add(metadata_used, needed),
                    metadata_budget_limit);
    }
  };
  if (depth > limits.max_entity_depth) {
    fail_capacity(CarouselDiagnosticReason::entity_depth_limit, depth == 0 ? 0 : depth - 1u, depth,
                  limits.max_entity_depth);
    return out;
  }
  if (bytes.size() > limits.max_resource_bytes) {
    fail_capacity(CarouselDiagnosticReason::decoded_resource_byte_limit, 0, bytes.size(),
                  limits.max_resource_bytes);
    return out;
  }
  std::size_t split = bytes.size();
  for (std::size_t i = 0; i + 3 < bytes.size(); ++i) {
    if (u8(bytes[i]) == '\r' && u8(bytes[i + 1]) == '\n' && u8(bytes[i + 2]) == '\r' &&
        u8(bytes[i + 3]) == '\n') {
      split = i;
      break;
    }
  }
  if (split == bytes.size()) {
    out.status = EntityStatus::opaque;
    out.body = bytes;
    return out;
  }
  if (split > limits.max_entity_header_bytes) {
    fail_capacity(CarouselDiagnosticReason::entity_header_limit, 0, split,
                  limits.max_entity_header_bytes);
    return out;
  }
  std::string location, type;
  bool location_seen = false;
  bool type_seen = false;
  std::vector<std::pair<std::string, std::string>> type_params;
  std::size_t pos = 0;
  const auto header_end = split + 2u; // includes the final CRLF after the last header line
  while (pos < header_end) {
    const auto line_start = pos;
    while (pos + 1 < header_end && !(u8(bytes[pos]) == '\r' && u8(bytes[pos + 1]) == '\n'))
      ++pos;
    if (pos + 1 >= header_end) {
      out.status = EntityStatus::malformed;
      return out;
    }
    std::string line;
    const auto line_bytes = pos - line_start;
    if (line_bytes > metadata_budget / 3u) {
      const auto needed = line_bytes > std::numeric_limits<std::size_t>::max() / 3u
                              ? std::numeric_limits<std::size_t>::max()
                              : line_bytes * 3u;
      metadata_failure(needed);
      return out;
    }
    metadata_budget -= line_bytes * 3u;
    line.reserve(pos - line_start);
    for (auto i = line_start; i < pos; ++i)
      line.push_back(static_cast<char>(u8(bytes[i])));
    pos += 2;
    const auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    auto name = line.substr(0, colon);
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    auto value = trim(line.substr(colon + 1));
    if (name == "content-location") {
      if (location_seen) {
        out.status = EntityStatus::malformed;
        return out;
      }
      location_seen = true;
      location = std::move(value);
    } else if (name == "content-type") {
      bool capacity_exceeded = false;
      std::size_t capacity_required = 0;
      if (type_seen || !parse_content_type(value, type, type_params, metadata_budget,
                                           capacity_exceeded, capacity_required)) {
        if (capacity_exceeded) {
          metadata_failure(capacity_required);
        } else
          out.status = EntityStatus::malformed;
        return out;
      }
      type_seen = true;
    }
  }
  out.status = EntityStatus::parsed;
  if (location_seen)
    out.content_location = std::move(location);
  if (!type.empty())
    out.content_type = std::move(type);
  out.content_type_parameters = std::move(type_params);
  const auto body = bytes.subspan(split + 4);
  const auto boundary_it =
      std::find_if(out.content_type_parameters.begin(), out.content_type_parameters.end(),
                   [](const auto &v) { return v.first == "boundary"; });
  if (out.content_type && out.content_type->starts_with("multipart/") &&
      (boundary_it == out.content_type_parameters.end() || boundary_it->second.empty())) {
    out.status = EntityStatus::malformed;
    return out;
  }
  if (out.content_type && out.content_type->starts_with("multipart/")) {
    if (boundary_it->second.size() + 2u > metadata_budget) {
      const auto needed = saturated_add(boundary_it->second.size(), 2u);
      metadata_failure(needed);
      return out;
    }
    metadata_budget -= boundary_it->second.size() + 2u;
    const auto marker = std::string("--") + boundary_it->second;

    struct Delimiter {
      std::size_t marker = 0;
      std::size_t after = 0;
      bool closing = false;
    };

    const auto find_delimiter = [&](std::size_t from) -> std::optional<Delimiter> {
      auto candidate =
          std::search(body.begin() + static_cast<std::ptrdiff_t>(from), body.end(),
                      reinterpret_cast<const std::byte *>(marker.data()),
                      reinterpret_cast<const std::byte *>(marker.data() + marker.size()));
      while (candidate != body.end()) {
        const auto offset = static_cast<std::size_t>(candidate - body.begin());
        const bool line_start = offset == 0 || (offset >= 2 && u8(body[offset - 2]) == '\r' &&
                                                u8(body[offset - 1]) == '\n');
        std::size_t suffix = offset + marker.size();
        bool closing = false;
        if (line_start && suffix + 1 < body.size() && u8(body[suffix]) == '-' &&
            u8(body[suffix + 1]) == '-') {
          closing = true;
          suffix += 2;
        }
        if (line_start) {
          while (suffix < body.size() && (u8(body[suffix]) == ' ' || u8(body[suffix]) == '\t'))
            ++suffix;
          if (suffix + 1 < body.size() && u8(body[suffix]) == '\r' && u8(body[suffix + 1]) == '\n')
            return Delimiter{offset, suffix + 2, closing};
        }
        candidate = std::search(candidate + 1, body.end(),
                                reinterpret_cast<const std::byte *>(marker.data()),
                                reinterpret_cast<const std::byte *>(marker.data() + marker.size()));
      }
      return std::nullopt;
    };
    auto delimiter = find_delimiter(0);
    if (!delimiter || delimiter->closing) {
      out.status = EntityStatus::malformed;
      return out;
    }
    std::size_t part_start = delimiter->after;
    bool closed = false;
    while (!closed) {
      const auto next = find_delimiter(part_start);
      if (!next || next->marker < part_start + 2u) {
        out.status = EntityStatus::malformed;
        return out;
      }
      if (out.parts.size() >= limits.max_multipart_parts) {
        fail_capacity(CarouselDiagnosticReason::multipart_part_limit, out.parts.size(),
                      out.parts.size() + 1u, limits.max_multipart_parts);
        return out;
      }
      if (sizeof(BroadcastEntity) > metadata_budget / 2u) {
        metadata_failure(sizeof(BroadcastEntity) * 2u);
        return out;
      }
      metadata_budget -= sizeof(BroadcastEntity) * 2u;
      const auto part_end = next->marker - 2u; // CRLF immediately before a delimiter is framing.
      out.parts.push_back(parse_entity(body.subspan(part_start, part_end - part_start), limits,
                                       metadata_budget, depth + 1, capacity_reason, capacity,
                                       metadata_budget_limit, metadata_budget_reason,
                                       base_working_bytes));
      closed = next->closing;
      part_start = next->after;
    }
  } else
    out.body = body;
  return out;
}

} // namespace

namespace {
struct InflateWorkspace {
  struct alignas(std::max_align_t) Allocation {
    size_t bytes;
  };

  size_t used = 0, limit = 256 * 1024;
  bool failed = false;

  static voidpf allocate(voidpf opaque, uInt count, uInt size) {
    auto &self = *static_cast<InflateWorkspace *>(opaque);
    if (size && count > (SIZE_MAX - sizeof(Allocation)) / size) {
      self.failed = true;
      return nullptr;
    }
    auto bytes = size_t(count) * size + sizeof(Allocation);
    if (bytes > self.limit - self.used) {
      self.failed = true;
      return nullptr;
    }
    auto p = static_cast<Allocation *>(std::calloc(1, bytes));
    if (!p) {
      self.failed = true;
      return nullptr;
    }
    p->bytes = bytes;
    self.used += bytes;
    return p + 1;
  }

  static void release(voidpf opaque, voidpf pointer) {
    if (!pointer)
      return;
    auto &self = *static_cast<InflateWorkspace *>(opaque);
    auto p = static_cast<Allocation *>(pointer) - 1;
    self.used -= p->bytes;
    std::free(p);
  }
};

size_t metadata_cost(const ModuleMetadata &content) {
  using kirino::storage::heap;
  size_t total = sizeof(ModuleContent) + sizeof(ModuleMetadata) + 256 +
                 content.resources.capacity() * sizeof(ResourceMetadata);
  total += content.info.descriptor_bytes.capacity() + heap(content.info.declared_type) +
           heap(content.info.declared_name);
  for (const auto &r : content.resources) {
    total += heap(r.content_location) + heap(r.content_type) + heap(r.locator);
    total += r.content_type_parameters.capacity() * sizeof(r.content_type_parameters[0]);
    for (const auto &[key, value] : r.content_type_parameters)
      total += heap(key) + heap(value);
  }
  for (const auto &[key, ordinals] : content.locator_index)
    total +=
        sizeof(std::pair<const std::string, std::vector<size_t>>) + 64 + heap(key) + heap(ordinals);
  return total;
}
} // namespace

ResourceBuildResult build_resources(std::shared_ptr<const CompletedModule> module,
                                    BroadcastBudget &budget, const KirinoBroadcastLimits &limits) {
  ResourceBuildResult out;
  const auto fail = [&](ResourceBuildStatus status, CarouselDiagnosticReason reason) {
    out.status = status;
    out.reason = reason;
    out.content.reset();
    return out;
  };
  try {
    if (module->wire.size() > limits.max_wire_module_bytes)
      return fail(ResourceBuildStatus::capacity_exceeded,
                  CarouselDiagnosticReason::module_size_limit);
    if (module->compression && module->compression->method != 0)
      return fail(ResourceBuildStatus::unsupported,
                  CarouselDiagnosticReason::unsupported_compression);
    auto decoded_size =
        module->compression ? size_t(module->compression->original_size) : module->wire.size();
    if (decoded_size > limits.max_expanded_module_bytes)
      return fail(ResourceBuildStatus::capacity_exceeded,
                  CarouselDiagnosticReason::decoded_resource_byte_limit);
    auto content = std::make_shared<ModuleContent>();
    content->module = std::move(module);
    content->bytes = content->module->wire;
    if (content->module->compression) {
      auto expanded = std::make_shared<ExpandedModuleBuffer>();
      expanded->lease = budget.reserve(sizeof(ExpandedModuleBuffer) + 64 + decoded_size, nullptr,
                                       false, LeaseKind::storage, LeaseCategory::expanded);
      expanded->bytes.resize(decoded_size);
      InflateWorkspace allocation;
      auto workspace = budget.reserve(allocation.limit + sizeof(InflateWorkspace), nullptr, false,
                                      LeaseKind::storage, LeaseCategory::expanded);
      z_stream stream{};
      stream.zalloc = InflateWorkspace::allocate;
      stream.zfree = InflateWorkspace::release;
      stream.opaque = &allocation;
      stream.next_in =
          reinterpret_cast<Bytef *>(const_cast<std::byte *>(content->module->wire.data()));
      stream.avail_in = uInt(content->module->wire.size());
      std::byte empty_output{};
      stream.next_out = decoded_size ? reinterpret_cast<Bytef *>(expanded->bytes.data())
                                     : reinterpret_cast<Bytef *>(&empty_output);
      stream.avail_out = decoded_size ? uInt(decoded_size) : 1;
      if (inflateInit(&stream) != Z_OK)
        return fail(allocation.failed ? ResourceBuildStatus::capacity_exceeded
                                      : ResourceBuildStatus::malformed,
                    allocation.failed ? CarouselDiagnosticReason::working_byte_limit
                                      : CarouselDiagnosticReason::decompression_failure);
      const auto status = inflate(&stream, Z_FINISH);
      const bool exact = status == Z_STREAM_END &&
                         stream.total_in == content->module->wire.size() &&
                         stream.total_out == decoded_size;
      inflateEnd(&stream);
      if (!exact)
        return fail(allocation.failed ? ResourceBuildStatus::capacity_exceeded
                                      : ResourceBuildStatus::malformed,
                    allocation.failed ? CarouselDiagnosticReason::working_byte_limit
                                      : CarouselDiagnosticReason::decompression_failure);
      content->expanded = std::move(expanded);
      content->bytes = content->expanded->bytes;
    }
    const auto metadata_work =
        std::min(limits.max_metadata_bytes,
                 saturated_add(saturated_add(4096, content->bytes.size() * 64),
                               content->module->info.descriptor_bytes.capacity() * 2 +
                                   (content->module->info.declared_type
                                        ? content->module->info.declared_type->size() * 128
                                        : 0) +
                                   (content->module->info.declared_name
                                        ? content->module->info.declared_name->size() * 16
                                        : 0)));
    kirino::analysis::count_work(kirino::analysis::Work::collection_build);
    auto metadata = std::make_shared<ModuleMetadata>();
    metadata->lease = budget.reserve(metadata_work);
    metadata->key = content->module->key;
    metadata->info = content->module->info;
    kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copies);
    kirino::analysis::count_work(kirino::analysis::Work::module_metadata_copy_bytes,
                                 module_info_copy_bytes(content->module->info));
    metadata->context = content->module->context;
    CarouselLimits parser_limits;
    parser_limits.max_resource_bytes = limits.max_expanded_module_bytes;
    parser_limits.max_entity_depth = limits.max_multipart_depth;
    parser_limits.max_multipart_parts = limits.max_module_resources;
    parser_limits.max_resource_count = limits.max_module_resources;
    parser_limits.max_working_bytes = limits.max_retained_bytes;
    const auto parser_cap = metadata_work / 4;
    size_t parser_budget = parser_cap;
    auto reason = CarouselDiagnosticReason::none;
    bool opaque = false;
    {
      BroadcastEntity root;
      bool direct = content->module->info.declared_type.has_value();
      if (direct) {
        std::string type;
        bool capacity = false;
        size_t required = 0;
        if (!parse_content_type(*content->module->info.declared_type, type,
                                root.content_type_parameters, parser_budget, capacity, required))
          return fail(capacity ? ResourceBuildStatus::capacity_exceeded
                               : ResourceBuildStatus::malformed,
                      capacity ? CarouselDiagnosticReason::entity_metadata_limit
                               : CarouselDiagnosticReason::entity_malformed);
        direct = !type.starts_with("multipart/");
        if (direct) {
          root.status = EntityStatus::parsed;
          root.content_type = std::move(type);
          root.body = content->bytes;
        }
      }
      if (!direct) {
        root = parse_entity(content->bytes, parser_limits, parser_budget, 0, reason, out.capacity,
                            parser_cap, CarouselDiagnosticReason::entity_metadata_limit, 0);
        if (content->module->info.declared_type && root.status != EntityStatus::capacity_exceeded &&
            (root.status != EntityStatus::parsed || !root.content_type ||
             !root.content_type->starts_with("multipart/")))
          return fail(ResourceBuildStatus::malformed, CarouselDiagnosticReason::entity_malformed);
        constexpr std::string_view header_prefix = "content-";
        const bool looks_like_header =
            content->bytes.size() >= header_prefix.size() &&
            std::equal(header_prefix.begin(), header_prefix.end(), content->bytes.begin(),
                       [](char expected, std::byte byte) {
                         auto c = u8(byte);
                         if (c >= 'A' && c <= 'Z')
                           c += 'a' - 'A';
                         return uint8_t(expected) == c;
                       });
        if (root.status == EntityStatus::opaque && looks_like_header)
          return fail(ResourceBuildStatus::malformed, CarouselDiagnosticReason::entity_malformed);
        if (root.status == EntityStatus::parsed && !root.content_type && !root.content_location) {
          root.status = EntityStatus::opaque;
          root.body = content->bytes;
        }
      }
      const auto stage = [&](const BroadcastEntity &entity, bool child, const auto &self) -> bool {
        if (entity.status != EntityStatus::parsed && entity.status != EntityStatus::opaque) {
          out.status = entity.status == EntityStatus::capacity_exceeded
                           ? ResourceBuildStatus::capacity_exceeded
                           : ResourceBuildStatus::malformed;
          out.reason = entity.status == EntityStatus::capacity_exceeded
                           ? reason
                           : CarouselDiagnosticReason::entity_malformed;
          return false;
        }
        if (child && (!entity.content_location || !entity.content_type)) {
          out.status = ResourceBuildStatus::malformed;
          out.reason = CarouselDiagnosticReason::entity_malformed;
          return false;
        }
        if (!entity.parts.empty()) {
          for (const auto &part : entity.parts)
            if (!self(part, true, self))
              return false;
          return true;
        }
        if (metadata->resources.size() >= limits.max_module_resources) {
          out.status = ResourceBuildStatus::capacity_exceeded;
          out.reason = CarouselDiagnosticReason::resource_count_limit;
          return false;
        }
        kirino::analysis::count_work(kirino::analysis::Work::resource_descriptor_builds);
        ResourceMetadata row;
        row.ordinal = metadata->resources.size();
        row.offset = entity.body.empty() ? 0 : size_t(entity.body.data() - content->bytes.data());
        row.length = entity.body.size();
        row.mapping = direct                                  ? ResourceMapping::direct
                      : entity.status == EntityStatus::opaque ? ResourceMapping::opaque
                                                              : ResourceMapping::entity;
        row.content_location = entity.content_location;
        row.content_type =
            entity.content_type ? entity.content_type : content->module->info.declared_type;
        row.content_type_parameters = entity.content_type_parameters;
        row.locator =
            row.content_location ? row.content_location : content->module->info.declared_name;
        opaque |= entity.status == EntityStatus::opaque;
        if (row.locator) {
          if (metadata->locator_index.empty())
            ++kirino::analysis::work_counts.index_build;
          metadata->locator_index[*row.locator].push_back(row.ordinal);
        }
        metadata->resources.push_back(std::move(row));
        return true;
      };
      if (!stage(root, false, stage))
        return out;
    }
    metadata->lease->commit_metadata(metadata_cost(*metadata));
    if (!api::allocate_monotonic(next_metadata_revision, metadata->revision))
      throw api::Error{KIRINO_LIMIT};
    content->metadata = std::move(metadata);
    out.content = std::move(content);
    out.status = opaque ? ResourceBuildStatus::opaque : ResourceBuildStatus::available;
    return out;
  } catch (const api::Error &e) {
    if (e.status != KIRINO_LIMIT)
      throw;
    return fail(ResourceBuildStatus::capacity_exceeded,
                CarouselDiagnosticReason::retained_byte_limit);
  }
}
} // namespace kirino::broadcast
