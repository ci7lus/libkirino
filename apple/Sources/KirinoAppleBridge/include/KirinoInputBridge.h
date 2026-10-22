/* SPDX-License-Identifier: MPL-2.0 */
#ifndef KIRINO_INPUT_BRIDGE_H
#define KIRINO_INPUT_BRIDGE_H
#include "kirino/dvr.h"
#include "kirino/source.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct KirinoAppleInput KirinoAppleInput;
/* Copies callbacks and retains their context. A C2 demuxer independently
 * retains the returned source. Call read/seek on a dedicated worker; cancel and
 * lifetime callbacks are thread-safe. info returns current byte capabilities;
 * source identity and acquisition ownership are provided separately to the
 * demux. */
KirinoAppleInput *kirino_apple_input_create(KirinoSource callbacks);
KirinoSource kirino_apple_input_source(KirinoAppleInput *);
void kirino_apple_input_release(KirinoAppleInput *);
#ifdef __cplusplus
}
#endif
#endif
