// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "reader_session.h"

namespace kirino::media_reader {
NSArray<id<METrackReader>> *track_readers(std::shared_ptr<ReaderSession>,
                                          std::shared_ptr<const RecordingWindow> head);
}
