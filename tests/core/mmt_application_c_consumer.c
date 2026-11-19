/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/mmt_application_presentation.h>

int main(void) {
  KirinoMMTApplicationData *data = NULL;
  KirinoMMTApplicationSnapshot *snapshot = NULL;
  KirinoMMTApplicationPage *page = NULL;
  if (kirino_mmt_application_data_create(NULL, &data) != KIRINO_OK)
    return 1;
  if (kirino_mmt_application_data_read(data, NULL, &page) != KIRINO_OK)
    return 2;
  const KirinoMMTApplicationPageView *view = kirino_mmt_application_page_view(page);
  if (!view || view->baseline.has_ait || view->baseline.layout)
    return 3;
  /* Page views remain borrowed from their owner; copy only the cursor here. */
  const KirinoMMTApplicationCursor cursor = view->next;
  kirino_mmt_application_page_release(page);
  if (!cursor.collector_id)
    return 4;
  if (kirino_mmt_application_data_snapshot(data, &snapshot) != KIRINO_OK)
    return 5;
  kirino_mmt_application_snapshot_retain(snapshot);
  kirino_mmt_application_data_release(data);
  KirinoMMTApplicationResourceScope scope = {0};
  KirinoMMTApplicationResourceResult resource = {0};
  const uint8_t path[] = "ui/index.html";
  if (kirino_mmt_application_snapshot_resource(snapshot, &scope, path, sizeof(path) - 1,
                                               &resource) != KIRINO_OK ||
      resource.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE || resource.resource)
    return 6;
  kirino_mmt_application_snapshot_release(snapshot);
  kirino_mmt_application_snapshot_release(snapshot);
  KirinoMMTApplicationLayoutView layout = {0};
  layout.has_background_color = true; /* Explicit black is distinct from absent. */
  if (!layout.has_background_color || layout.background_color_rgb != 0)
    return 7;
  return 0;
}
