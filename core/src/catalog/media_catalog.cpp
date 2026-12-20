// SPDX-License-Identifier: MPL-2.0
#include "catalog/codec_metadata.hpp"
#include "demux/catalog_metadata.hpp"
#include "demux/demux_internal.hpp"
#include "si/si_internal.hpp"
#include <algorithm>
#include <tuple>

namespace {
KirinoCodec codec(uint8_t type) {
  switch (type) {
  case 2:
    return KIRINO_CODEC_MPEG2VIDEO;
  case 0x1b:
    return KIRINO_CODEC_H264;
  case 0x24:
    return KIRINO_CODEC_HEVC;
  case 0xf:
    return KIRINO_CODEC_AAC;
  case 0x11:
    return KIRINO_CODEC_AAC_LATM;
  default:
    return KIRINO_CODEC_UNKNOWN;
  }
}

AVCodecID native_codec(KirinoCodec c) {
  switch (c) {
  case KIRINO_CODEC_MPEG2VIDEO:
    return AV_CODEC_ID_MPEG2VIDEO;
  case KIRINO_CODEC_H264:
    return AV_CODEC_ID_H264;
  case KIRINO_CODEC_HEVC:
    return AV_CODEC_ID_HEVC;
  case KIRINO_CODEC_AAC:
    return AV_CODEC_ID_AAC;
  case KIRINO_CODEC_AAC_LATM:
    return AV_CODEC_ID_AAC_LATM;
  case KIRINO_CODEC_ARIB_CAPTION:
    return AV_CODEC_ID_ARIB_CAPTION;
  default:
    return AV_CODEC_ID_NONE;
  }
}

KirinoMediaKind kind(uint8_t type) {
  switch (type) {
  case 1:
  case 2:
  case 0x10:
  case 0x1b:
  case 0x24:
    return KIRINO_MEDIA_VIDEO;
  case 3:
  case 4:
  case 0xf:
  case 0x11:
    return KIRINO_MEDIA_AUDIO;
  default:
    return KIRINO_MEDIA_UNKNOWN;
  }
}

AVStream *find_stream(AVFormatContext *format, uint16_t sid, uint16_t pid) {
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    auto *program = format->programs[i];
    if (program->program_num != sid)
      continue;
    for (unsigned n = 0; n < program->nb_stream_indexes; ++n) {
      auto *stream = format->streams[program->stream_index[n]];
      if (stream->id == pid)
        return stream;
    }
  }
  return nullptr;
}

bool compatible(const kirino::analysis::Content &content, AVFormatContext *format,
                uint16_t selected) {
  for (const auto &service : content.services) {
    if (service.transport.value.ts.service_id != selected)
      continue;
    for (unsigned n = 0; n < format->nb_programs; ++n) {
      const auto *program = format->programs[n];
      if (program->program_num != selected || program->pmt_pid != service.details.ts.pmt_pid ||
          program->pmt_version != service.details.ts.pmt_version ||
          program->nb_stream_indexes != service.component_count)
        continue;
      bool matches = true;
      for (size_t i = 0; i < service.component_count; ++i) {
        const auto &c = service.components[i];
        auto *stream = find_stream(format, selected, c.transport.value.ts.pid);
        auto expected = native_codec(codec(c.transport.value.ts.stream_type));
        if (!stream || (expected != AV_CODEC_ID_NONE && stream->codecpar->codec_id != expected)) {
          matches = false;
          break;
        }
      }
      if (matches)
        return true;
    }
  }
  return false;
}
} // namespace

std::array<int64_t, 21> kirino::catalog::stream_shape(const AVStream &s) {
  const auto &p = *s.codecpar;
  return {{s.id,
           p.codec_id,
           p.format,
           p.width,
           p.height,
           p.sample_aspect_ratio.num,
           p.sample_aspect_ratio.den,
           p.color_primaries,
           p.color_trc,
           p.color_space,
           p.color_range,
           p.sample_rate,
           p.ch_layout.nb_channels,
           p.ch_layout.order,
           p.ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? int64_t(p.ch_layout.u.mask) : 0,
           s.time_base.num,
           s.time_base.den,
           p.profile,
           p.level,
           p.framerate.num,
           p.framerate.den}};
}

void kirino::catalog::enrich(KirinoMediaTrackView &t, const AVCodecParameters &p,
                             KirinoMetadataEvidence evidence) {
  if (t.kind == KIRINO_MEDIA_VIDEO || t.kind == KIRINO_MEDIA_AUDIO)
    t.codec_metadata = codec_metadata(p.codec_id, p.profile, p.level, evidence);
  if (t.kind == KIRINO_MEDIA_VIDEO) {
    auto &v = t.video;
    v.nominal_frame_rate = frame_rate(p.framerate, evidence);
    if (p.width > 0 && p.height > 0) {
      v.width = p.width;
      v.height = p.height;
      v.dimensions_evidence = evidence;
    }
    if (p.sample_aspect_ratio.num > 0 && p.sample_aspect_ratio.den > 0) {
      v.sar_num = p.sample_aspect_ratio.num;
      v.sar_den = p.sample_aspect_ratio.den;
      v.sar_evidence = evidence;
    }
    if (p.color_primaries != AVCOL_PRI_UNSPECIFIED)
      v.color_primaries = p.color_primaries;
    if (p.color_trc != AVCOL_TRC_UNSPECIFIED)
      v.transfer_characteristics = p.color_trc;
    if (p.color_space != AVCOL_SPC_UNSPECIFIED)
      v.matrix_coefficients = p.color_space;
    v.color_range = p.color_range == AVCOL_RANGE_MPEG   ? 1
                    : p.color_range == AVCOL_RANGE_JPEG ? 2
                                                        : 0;
    if (v.color_primaries || v.transfer_characteristics || v.matrix_coefficients || v.color_range)
      v.color_evidence = evidence;
  } else if (t.kind == KIRINO_MEDIA_AUDIO) {
    auto &a = t.audio;
    a.channels = std::max(0, p.ch_layout.nb_channels);
    a.sample_rate = std::max(0, p.sample_rate);
    if (p.ch_layout.order == AV_CHANNEL_ORDER_NATIVE) {
      a.channel_mask = p.ch_layout.u.mask;
      if (a.channel_mask == AV_CH_LAYOUT_MONO)
        a.layout = KIRINO_AUDIO_MONO;
      else if (a.channel_mask == AV_CH_LAYOUT_STEREO)
        a.layout = KIRINO_AUDIO_STEREO;
      else if (a.channel_mask == AV_CH_LAYOUT_5POINT1 ||
               a.channel_mask == AV_CH_LAYOUT_5POINT1_BACK)
        a.layout = KIRINO_AUDIO_SURROUND_5_1;
      else if (a.channel_mask)
        a.layout = KIRINO_AUDIO_LAYOUT_OTHER;
    }
    if (a.channels || a.sample_rate)
      a.evidence = evidence;
  }
}

KirinoMediaCatalog *KirinoDemux::media_catalog() {
  if (mmt)
    return mmt->media_catalog();
  auto programs = io.programs();
  if (!programs)
    throw kirino::api::Error{KIRINO_INVALID_DATA};
  if (format->nb_streams > media_shapes.size())
    throw kirino::api::Error{KIRINO_LIMIT};
  const auto *program = selected();
  if (!program || program->nb_stream_indexes > media_program_indexes.size())
    throw kirino::api::Error{KIRINO_LIMIT};
  bool same_program =
      media_cache && program->pmt_pid == media_pmt_pid &&
      program->pmt_version == media_pmt_version &&
      program->nb_stream_indexes == media_program_count &&
      std::equal(media_program_indexes.begin(), media_program_indexes.begin() + media_program_count,
                 program->stream_index);
  bool unchanged = media_cache && media_si_revision == programs->media_content_revision &&
                   media_acquisition == programs->summary.observation.acquisition_epoch &&
                   same_program && media_service == selected_service &&
                   media_audio_header_revision == audio_header_revision &&
                   media_shape_count == format->nb_streams &&
                   (catalog_position < 0 || uint64_t(catalog_position) < media_next_boundary);
  for (unsigned i = 0; unchanged && i < format->nb_streams; ++i)
    unchanged = media_shapes[i] == kirino::catalog::stream_shape(*format->streams[i]);
  if (unchanged) {
    kirino_media_catalog_retain(media_cache.get());
    return media_cache.get();
  }
  const kirino::analysis::ProgramPublication *chosen = nullptr, *first_future = nullptr;
  uint64_t boundary = UINT64_MAX;
  bool ambiguous = false;
  // Timestamp probes can leave compatible PMTs ahead of the seek destination.
  // Use history only until the current acquisition has its own applicable PMT.
  auto priority = [&](const kirino::analysis::ProgramPublication &p) {
    const auto acquisition = p.observation.acquisition_epoch;
    return std::tuple{acquisition == programs->summary.observation.acquisition_epoch, p.offset,
                      acquisition};
  };
  auto consider = [&](const kirino::analysis::ProgramPublication &p) {
    if (!compatible(*p.content, format, selected_service))
      return;
    if (catalog_position >= 0 && p.offset > uint64_t(catalog_position)) {
      boundary = std::min(boundary, p.offset);
      if (!first_future || p.offset < first_future->offset)
        first_future = &p;
      return;
    }
    if (catalog_position < 0 && chosen && chosen->content != p.content) {
      for (size_t i = 0; i < chosen->content->services.size(); ++i) {
        const auto &a = chosen->content->services[i];
        if (a.transport.value.ts.service_id != selected_service)
          continue;
        for (const auto &b : p.content->services)
          if (b.transport.value.ts.service_id == selected_service)
            for (size_t n = 0; n < a.component_count; ++n)
              if (a.components[n].id.value != b.components[n].id.value)
                ambiguous = true;
      }
    }
    if (!chosen || priority(p) > priority(*chosen))
      chosen = &p;
  };
  for (const auto &p : programs->program_history)
    consider(p);
  for (const auto &[sid, p] : programs->initial_programs) {
    (void)sid;
    consider(p);
  }
  if (!chosen && programs->preparing_programs)
    chosen = first_future;
  std::shared_ptr<const kirino::analysis::Content> content;
  KirinoObservationID observation{};
  uint64_t observed_offset = 0;
  if (chosen && !ambiguous) {
    content = chosen->content;
    observation = chosen->observation;
    observed_offset = chosen->offset;
  } else if (media_programs && compatible(*media_programs, format, selected_service)) {
    content = media_programs;
    observation = media_programs_observation;
    observed_offset = media_cache->view.observed_offset;
  } else
    throw kirino::api::Error{ambiguous ? KIRINO_LIMIT : KIRINO_AGAIN};
  bool same_shape = same_program && media_shape_count == format->nb_streams &&
                    media_service == selected_service &&
                    media_audio_header_revision == audio_header_revision;
  for (unsigned i = 0; same_shape && i < format->nb_streams; ++i)
    same_shape = media_shapes[i] == kirino::catalog::stream_shape(*format->streams[i]);
  auto record = [&] {
    media_audio_header_revision = audio_header_revision;
    media_si_revision = programs->media_content_revision;
    media_acquisition = programs->summary.observation.acquisition_epoch;
    media_service = selected_service;
    media_shape_count = format->nb_streams;
    media_next_boundary = boundary;
    media_pmt_pid = program->pmt_pid;
    media_pmt_version = program->pmt_version;
    media_program_count = program->nb_stream_indexes;
    std::copy_n(program->stream_index, media_program_count, media_program_indexes.begin());
    for (unsigned i = 0; i < format->nb_streams; ++i)
      media_shapes[i] = kirino::catalog::stream_shape(*format->streams[i]);
  };
  if (same_shape && content == media_programs) {
    record();
    kirino_media_catalog_retain(media_cache.get());
    return media_cache.get();
  }
  for (auto &header : audio_headers) {
    if (!header.id.value)
      continue;
    bool retained = false;
    for (const auto &service : content->services)
      for (size_t n = 0; n < service.component_count; ++n) {
        const auto id = service.components[n].id;
        retained |= header.id.value == id.value && header.id.source.value == id.source.value;
      }
    if (!retained || header.epoch != epoch)
      header = {};
  }
  auto out = std::make_unique<KirinoMediaCatalog>();
  for (const auto &service : content->services) {
    if (!service.id.value)
      continue;
    KirinoMediaServiceView svc{};
    svc.id = service.id;
    svc.selected = service.transport.value.ts.service_id == selected_service;
    svc.transport.kind = KIRINO_TRANSPORT_TS;
    svc.transport.value.ts = {service.transport.value.ts.transport_stream_id,
                              service.transport.value.ts.service_id};
    out->services.push_back(svc);
    if (service.transport.value.ts.service_id == selected_service)
      out->view.selected_service = service.id;
    for (size_t n = 0; n < service.component_count; ++n) {
      const auto &component = service.components[n];
      if (!component.id.value)
        continue;
      KirinoMediaTrackView t{};
      t.id = component.id;
      t.service = service.id;
      t.observed_offset = component.observed_offset;
      t.codec = codec(component.transport.value.ts.stream_type);
      t.kind = kind(component.transport.value.ts.stream_type);
      t.has_component_tag = component.has_component_tag;
      t.component_tag = component.component_tag;
      t.has_data_component_id = component.details.ts.has_data_component_id;
      t.data_component_id = component.details.ts.data_component_id;
      t.has_caption_timing = component.details.ts.has_caption_timing;
      t.caption_timing = component.details.ts.caption_timing;
      if (component.transport.value.ts.stream_type == 6 &&
          component.details.ts.has_data_component_id &&
          component.details.ts.data_component_id == 0x0008 && component.has_component_tag) {
        t.caption_profile = KIRINO_CAPTION_PROFILE_A;
        if (component.component_tag >= 0x30 && component.component_tag <= 0x37 &&
            (!component.details.ts.has_caption_timing || component.details.ts.caption_timing == 1))
          t.caption_plane = KIRINO_CAPTION_PLANE_CAPTION;
        if (component.component_tag >= 0x38 && component.component_tag <= 0x3f &&
            (!component.details.ts.has_caption_timing || component.details.ts.caption_timing == 0 ||
             component.details.ts.caption_timing == 2))
          t.caption_plane = KIRINO_CAPTION_PLANE_SUPERIMPOSE;
      }
      if (component.transport.value.ts.stream_type == 6 &&
          component.details.ts.has_data_component_id &&
          component.details.ts.data_component_id == 0x0012 && component.has_component_tag &&
          component.component_tag == 0x87 &&
          (!component.details.ts.has_caption_timing || component.details.ts.caption_timing == 1)) {
        t.caption_profile = KIRINO_CAPTION_PROFILE_C;
        t.caption_plane = KIRINO_CAPTION_PLANE_CAPTION;
      }
      if (t.caption_plane == KIRINO_CAPTION_PLANE_UNKNOWN)
        t.caption_profile = KIRINO_CAPTION_PROFILE_UNKNOWN;
      t.transport.kind = KIRINO_TRANSPORT_TS;
      t.transport.value.ts = {
          service.details.ts.original_network_id,  service.transport.value.ts.transport_stream_id,
          service.transport.value.ts.service_id,   service.details.ts.pmt_pid,
          component.transport.value.ts.pid,        service.details.ts.has_original_network_id,
          component.transport.value.ts.stream_type};
      auto &languages = out->languages.emplace_back();
      if (component.language_count)
        languages.assign(component.languages, component.languages + component.language_count);
      t.languages = languages.data();
      t.language_count = languages.size();
      t.audio.declared_layout = component.declared_audio_layout;
      t.audio.has_main_component = component.has_main_component;
      t.audio.main_component = component.main_component;
      auto *stream = find_stream(format, service.transport.value.ts.service_id,
                                 component.transport.value.ts.pid);
      if (stream && component.transport.value.ts.stream_type == 6 &&
          stream->codecpar->codec_id == AV_CODEC_ID_ARIB_CAPTION) {
        t.codec = KIRINO_CODEC_ARIB_CAPTION;
        t.kind = KIRINO_MEDIA_CAPTION;
      }
      if (stream && stream->codecpar->codec_id == AV_CODEC_ID_ARIB_CAPTION &&
          ((stream->codecpar->profile == AV_PROFILE_ARIB_PROFILE_A &&
            t.caption_profile != KIRINO_CAPTION_PROFILE_A) ||
           (stream->codecpar->profile == AV_PROFILE_ARIB_PROFILE_C &&
            t.caption_profile != KIRINO_CAPTION_PROFILE_C))) {
        t.caption_profile = KIRINO_CAPTION_PROFILE_UNKNOWN;
        t.caption_plane = KIRINO_CAPTION_PLANE_UNKNOWN;
      }
      bool matching = stream && stream->codecpar->codec_id == native_codec(t.codec) &&
                      t.codec != KIRINO_CODEC_UNKNOWN;
      if (matching)
        kirino::catalog::enrich(t, *stream->codecpar,
                                config.inspection == KIRINO_INSPECTION_HEADERS_ONLY
                                    ? KIRINO_EVIDENCE_HEADER
                                    : KIRINO_EVIDENCE_BACKEND);
      if (matching && t.codec == KIRINO_CODEC_AAC)
        for (const auto &header : audio_headers)
          if (header.id.source.value == t.id.source.value && header.id.value == t.id.value &&
              header.epoch == epoch) {
            const auto &p = header.state.presentation;
            t.audio.layout = p.layout;
            t.audio.channels = p.channels;
            t.audio.sample_rate = p.sample_rate;
            t.audio.channel_mask = p.mask;
            t.audio.evidence = KIRINO_EVIDENCE_HEADER;
            break;
          }
      if (t.codec == KIRINO_CODEC_UNKNOWN) {
        t.demux = t.decode = t.output =
            t.selection = {KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_UNKNOWN_CODEC};
      } else {
        t.demux = {matching ? KIRINO_CAPABILITY_AVAILABLE : KIRINO_CAPABILITY_PENDING,
                   matching ? 0u : KIRINO_CAPABILITY_REASON_HEADER};
        t.decode =
            (t.codec == KIRINO_CODEC_ARIB_CAPTION || avcodec_find_decoder(native_codec(t.codec)))
                ? KirinoCapability{KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_FORMAT}
                : KirinoCapability{KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_BACKEND};
        t.output = {KIRINO_CAPABILITY_PENDING, KIRINO_CAPABILITY_REASON_OUTPUT};
        t.selection = t.decode.state == KIRINO_CAPABILITY_UNSUPPORTED ? t.decode : t.output;
      }
      if (t.kind == KIRINO_MEDIA_CAPTION && t.caption_profile == KIRINO_CAPTION_PROFILE_UNKNOWN)
        t.decode = t.selection = {KIRINO_CAPABILITY_UNSUPPORTED, KIRINO_CAPABILITY_REASON_FORMAT};
      t.caption_format = t.kind == KIRINO_MEDIA_CAPTION ? KIRINO_CAPTION_FORMAT_B24
                                                        : KIRINO_CAPTION_FORMAT_UNKNOWN;
      out->tracks.push_back(t);
    }
  }
  out->view.source = programs->summary.observation.source;
  out->view.observation = observation;
  out->view.revision = ++media_revision;
  out->view.observed_offset = observed_offset;
  out->view.services = out->services.data();
  out->view.service_count = out->services.size();
  out->view.tracks = out->tracks.data();
  out->view.track_count = out->tracks.size();
  size_t bytes = sizeof(KirinoMediaCatalog) + 64 +
                 out->services.capacity() * sizeof(KirinoMediaServiceView) +
                 out->tracks.capacity() * sizeof(KirinoMediaTrackView) +
                 out->languages.capacity() * sizeof(std::vector<KirinoLanguageView>);
  for (const auto &languages : out->languages)
    bytes += languages.capacity() * sizeof(KirinoLanguageView);
  out->budget_reservation = std::make_shared<kirino::analysis::Reservation>(
      catalog_budget, kirino::analysis::Usage{0, bytes, bytes, 1});
  media_cache.reset(out.release());
  media_programs = content;
  media_programs_observation = observation;
  record();
  kirino_media_catalog_retain(media_cache.get());
  return media_cache.get();
}

const kirino::demux::AacPresentation *KirinoDemux::observe_audio_header(KirinoTrackID id,
                                                                        const AVPacket &packet) {
  if (packet.size <= 0 || (packet.flags & AV_PKT_FLAG_CORRUPT))
    return nullptr;
  auto found = std::find_if(audio_headers.begin(), audio_headers.end(), [&](const auto &entry) {
    return entry.id.value == id.value && entry.id.source.value == id.source.value &&
           entry.epoch == epoch;
  });
  if (found == audio_headers.end()) {
    found = std::find_if(audio_headers.begin(), audio_headers.end(), [&](const auto &entry) {
      return !entry.id.value || entry.epoch != epoch;
    });
    if (found == audio_headers.end())
      throw kirino::api::Error{KIRINO_LIMIT};
    *found = {id, epoch, {}};
  }
  const auto previous = found->state.presentation;
  found->state.observe({packet.data, size_t(packet.size)});
  if (previous != found->state.presentation)
    ++audio_header_revision;
  if (!found->state.presentation.sample_rate) {
    *found = {};
    return nullptr;
  }
  return &found->state.presentation;
}

void KirinoDemux::observe_header_audio(const AVPacket &packet) {
  auto *stream = format->streams[packet.stream_index];
  if (stream->codecpar->codec_id != AV_CODEC_ID_AAC)
    return;
  const auto saved_service = selected_service;

  struct Restore {
    KirinoDemux &demux;
    uint16_t service;

    ~Restore() { demux.selected_service = service; }
  } restore{*this, saved_service};

  catalog_position = io.physical_position(packet.pos);
  if (catalog_position < 0)
    return;
  for (unsigned i = 0; i < format->nb_programs; ++i) {
    const auto *program = format->programs[i];
    if (requested_sid && requested_sid != program->program_num)
      continue;
    if (std::find(program->stream_index, program->stream_index + program->nb_stream_indexes,
                  unsigned(packet.stream_index)) ==
        program->stream_index + program->nb_stream_indexes)
      continue;
    selected_service = uint16_t(program->program_num);
    try {
      std::unique_ptr<KirinoMediaCatalog, decltype(&kirino_media_catalog_release)> current(
          media_catalog(), kirino_media_catalog_release);
      if (current->view.observed_offset > uint64_t(catalog_position))
        continue;
      for (const auto &track : current->tracks)
        if (track.transport.value.ts.service_id == selected_service &&
            track.transport.value.ts.pid == stream->id && track.codec == KIRINO_CODEC_AAC) {
          if (const auto *header = observe_audio_header(track.id, packet)) {
            auto &parameters = *stream->codecpar;
            parameters.sample_rate = int(header->sample_rate);
            av_channel_layout_uninit(&parameters.ch_layout);
            if (header->mask)
              av_channel_layout_from_mask(&parameters.ch_layout, header->mask);
            else
              parameters.ch_layout.nb_channels = int(header->channels);
          }
          break;
        }
    } catch (const kirino::api::Error &error) {
      if (error.status != KIRINO_AGAIN)
        throw;
    }
  }
}

extern "C" KirinoStatus kirino_demux_media_catalog(KirinoDemux *demux, KirinoMediaCatalog **out) {
  if (out)
    *out = nullptr;
  if (!demux || !out)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    *out = demux->media_catalog();
    return KIRINO_OK;
  });
}
