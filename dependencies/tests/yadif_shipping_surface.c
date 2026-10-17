// SPDX-License-Identifier: MPL-2.0
/* Verify the production FFmpeg filter does not expose the test injection
 * option. */

#include <stdio.h>

#include <libavfilter/avfilter.h>
#include <libavutil/opt.h>

int main(void) {
  const AVFilter *filter = avfilter_get_by_name("yadif_videotoolbox");
  if (!filter || !filter->priv_class) {
    fputs("FAIL: production YADIF VideoToolbox filter is unavailable\n", stderr);
    return 1;
  }

  const AVClass *fake_object = filter->priv_class;
  const AVOption *option =
      av_opt_find(&fake_object, "kirino_test_failure_stage", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ);
  if (option) {
    fputs("FAIL: production filter exposes test-only Metal failure option\n", stderr);
    return 1;
  }

  puts("PASS: production filter has no test-only Metal failure option");
  return 0;
}
