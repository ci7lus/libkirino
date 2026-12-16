// SPDX-License-Identifier: MPL-2.0
#pragma once
#import <MediaExtension/MEFormatReader.h>

typedef NS_ENUM(NSInteger, KirinoMediaReaderFormat) {
  KirinoMediaReaderFormatAutomatic,
  KirinoMediaReaderFormatTransportStream,
  KirinoMediaReaderFormatMMT,
};

/// Reads finite recordings. The extension chooses filenames and UTIs.
/// The first load checks the actual container (MPEG-TS or MMT/TLV).
FOUNDATION_EXPORT
id<MEFormatReader> _Nullable KirinoCreateMediaReader(MEByteSource *_Nonnull source,
                                                     KirinoMediaReaderFormat format,
                                                     NSError *_Nullable *_Nullable error);
