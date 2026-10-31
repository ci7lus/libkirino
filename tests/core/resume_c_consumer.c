/* SPDX-License-Identifier: MPL-2.0 */
#include "kirino/demux.h"
#include <assert.h>

int main(void) {
  KirinoResumeRequest request = {0};
  KirinoResumeReport report = {0};
  KirinoResumeProof *proof = NULL;
  KirinoTransportCapabilities capabilities = {0};
  assert(kirino_demux_prepare_resume(NULL, NULL, &request, &proof, &report) == KIRINO_INVALID_DATA);
  assert(proof == NULL);
  assert(kirino_demux_transport_capabilities(NULL, &capabilities) == KIRINO_INVALID_DATA);
  assert(kirino_resume_proof_view(NULL) == NULL);
  size_t copied = 1;
  assert(kirino_resume_proof_copy(NULL, 0, NULL, 0, &copied) == KIRINO_INVALID_DATA);
  assert(copied == 0);
  kirino_resume_proof_retain(NULL);
  kirino_resume_proof_release(NULL);
  return 0;
}
