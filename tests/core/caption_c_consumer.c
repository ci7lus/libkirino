/* SPDX-License-Identifier: MPL-2.0 */
#include "kirino/caption.h"
#include <stdio.h>

struct ObserverState {
  KirinoCaptionBudget *budget;
  unsigned refs, notifications;
};

static void observer_retain(void *p) { ((struct ObserverState *)p)->refs++; }

static void observer_release(void *p) { ((struct ObserverState *)p)->refs--; }

static void observer_notify(void *p) {
  struct ObserverState *state = p;
  (void)kirino_caption_budget_usage(state->budget);
  state->notifications++;
}

int main(void) {
  KirinoCaptionConfig foreign = {.format = KIRINO_CAPTION_FORMAT_B24,
                                 .profile = KIRINO_CAPTION_PROFILE_A,
                                 .source = {1},
                                 .observation = {{2}, 1}};
  KirinoCaption *invalid = NULL;
  if (kirino_caption_create(&foreign, &invalid) != KIRINO_INVALID_DATA || invalid) {
    kirino_caption_destroy(invalid);
    return 11;
  }
  KirinoCaptionBudget *budget = NULL;
  KirinoCaptionBudgetConfig limits = {.max_snapshots = 1, .max_images = 1};
  if (kirino_caption_budget_create(&limits, &budget) != KIRINO_OK)
    return 1;
  struct ObserverState state = {budget, 0, 0};
  KirinoCaptionBudgetObserver observer = {&state, observer_retain, observer_release,
                                          observer_notify};
  if (kirino_caption_budget_set_observer(budget, &observer) != KIRINO_OK || state.refs != 1)
    return 12;
  KirinoCaptionConfig config = {.format = KIRINO_CAPTION_FORMAT_B24,
                                .profile = KIRINO_CAPTION_PROFILE_A,
                                .epoch = 7,
                                .budget = budget};
  KirinoCaption *caption = NULL;
  if (kirino_caption_create(&config, &caption) != KIRINO_OK)
    return 2;
  KirinoTime now = {1000, 1000, 7, true};
  KirinoTime future = {2000, 1000, 7, true};
  if (kirino_caption_advance(caption, future) != KIRINO_OK ||
      kirino_caption_advance(caption, now) != KIRINO_CANCELLED ||
      kirino_caption_advance(NULL, now) != KIRINO_INVALID_DATA)
    return 14;
  KirinoCaptionSnapshot *saved = NULL, *refused = NULL;
  if (kirino_caption_select(caption, NULL, now, &saved) != KIRINO_OK || !saved)
    return 3;
  if (kirino_caption_select(caption, NULL, now, &refused) != KIRINO_LIMIT || refused)
    return 4;
  kirino_caption_snapshot_retain(saved);
  kirino_caption_snapshot_release(saved);
  kirino_caption_reset(caption, 8);
  now.epoch = 8;
  if (kirino_caption_advance(caption, now) != KIRINO_OK ||
      kirino_caption_advance(caption, future) != KIRINO_CANCELLED)
    return 15;
  kirino_caption_destroy(caption);
  const KirinoCaptionSnapshotView *view = kirino_caption_snapshot_view(saved);
  if (!view || view->epoch != 7 || view->state != KIRINO_CAPTION_UNOBSERVED || view->text_size)
    return 5;
  KirinoCaptionRenderer *renderer = NULL;
  if (kirino_caption_renderer_create(NULL, &renderer) != KIRINO_OK)
    return 6;
  KirinoCaptionRenderRequest request = {.width = 960, .height = 540};
  KirinoCaptionImage *image = NULL;
  if (kirino_caption_snapshot_render(renderer, saved, &request, &image) != KIRINO_OK || !image)
    return 7;
  KirinoCaptionImage *second_image = NULL;
  if (kirino_caption_snapshot_render(renderer, saved, &request, &second_image) != KIRINO_LIMIT ||
      second_image)
    return 10;
  kirino_caption_renderer_destroy(renderer);
  kirino_caption_snapshot_release(saved);
  if (kirino_caption_image_view(image)->epoch != 7)
    return 8;
  kirino_caption_image_release(image);
  KirinoCaptionUsage usage = kirino_caption_budget_usage(budget);
  if (usage.document_bytes || usage.snapshots || usage.image_bytes || usage.images)
    return 9;
  if (!state.notifications || kirino_caption_budget_set_observer(budget, NULL) != KIRINO_OK ||
      state.refs)
    return 13;
  kirino_caption_budget_release(budget);
  puts("PASS owned C caption snapshots and budget release");
  return 0;
}
