// SPDX-License-Identifier: MPL-2.0
// Link this executable with captions.mm and the real core dylib. The executable's
// factory replaces only the renderer factory at the actual bridge call boundary.
#include "KirinoCaptions.h"
#include "caption_fixture.hpp"
#include <iostream>
using namespace caption_fixture;
static unsigned factory_calls = 0;

extern "C" KirinoStatus kirino_caption_renderer_create(const KirinoCaptionRenderConfig *,
                                                       KirinoCaptionRenderer **out) {
  ++factory_calls;
  *out = nullptr;
  return KIRINO_UNSUPPORTED;
}

int main() {
  try {
    KirinoCaptionConfig config{};
    config.format = KIRINO_CAPTION_FORMAT_B24;
    config.profile = KIRINO_CAPTION_PROFILE_A;
    KirinoAppleCaptions *raw = nullptr;
    CHECK_EQ(kirino_apple_captions_create(&config, &raw), KIRINO_OK);
    CHECK_EQ(factory_calls, 0u);
    std::unique_ptr<KirinoAppleCaptions, decltype(&kirino_apple_captions_release)> store(
        raw, kirino_apple_captions_release);
    auto feed_store = [&](const Bytes &bytes) {
      KirinoPacket packet;
      packet.view.codec = KIRINO_CODEC_ARIB_CAPTION;
      packet.view.pts = {1000, 1000, 0, true};
      packet.view.payload = bytes.data();
      packet.view.payload_size = bytes.size();
      CHECK_EQ(kirino_apple_captions_feed(raw, &packet), KIRINO_OK);
    };
    feed_store(management());
    feed_store(statement());
    auto select = [&] {
      KirinoCaptionSnapshot *snapshot = nullptr;
      CHECK_EQ(kirino_apple_captions_select(raw, nullptr, {1000, 1000, 0, true}, &snapshot),
               KIRINO_OK);
      CHECK_EQ(kirino_caption_snapshot_view(snapshot)->state, KIRINO_CAPTION_AVAILABLE);
      CHECK_GT(kirino_caption_snapshot_view(snapshot)->text_size, 0u);
      kirino_caption_snapshot_release(snapshot);
    };
    select();
    CHECK_EQ(factory_calls, 0u);
    KirinoCaptionImage *image = nullptr;
    CHECK_EQ(kirino_apple_captions_render(raw, {1000, 1000, 0, true}, 960, 540, &image),
             KIRINO_UNSUPPORTED);
    CHECK(!image);
    CHECK_EQ(factory_calls, 1u);
    select(); // Failed legacy raster initialization must leave decode/metadata alive.
    feed_store(statement({0x0e, 0x42}));
    select();
    KirinoCaptionRenderer *document_renderer = nullptr;
    CHECK_EQ(kirino_caption_renderer_create(nullptr, &document_renderer), KIRINO_UNSUPPORTED);
    select(); // The independent document render path has the same isolation.
    CHECK_EQ(factory_calls, 2u);
    std::cout << "PASS lazy renderer and metadata survives actual factory failure\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "FAIL " << e.what() << '\n';
    return 1;
  }
}
