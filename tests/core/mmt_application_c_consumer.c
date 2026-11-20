/* SPDX-License-Identifier: MPL-2.0 */
#include <kirino/mmt_application_directory.h>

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
  KirinoMMTApplicationDirectoryResult directory = {0};
  KirinoMMTApplicationDirectoryCacheResult cached = {0};
  if (kirino_mmt_application_snapshot_directory(snapshot, &scope, NULL, 0, &directory) !=
          KIRINO_OK ||
      directory.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE || directory.directory)
    return 8;
  if (kirino_mmt_application_snapshot_cache_directory(snapshot, &scope, NULL, 0, &cached) !=
          KIRINO_OK ||
      cached.status != KIRINO_MMT_APPLICATION_RESOURCE_STALE || cached.cache)
    return 9;
  if (kirino_mmt_application_data_directory(NULL, &scope, NULL, 0, &directory) !=
      KIRINO_INVALID_DATA)
    return 10;
  if (kirino_mmt_application_projection_directory(NULL, &scope, NULL, 0, &directory) !=
      KIRINO_INVALID_DATA)
    return 11;
  if (kirino_mmt_application_data_cache_directory(NULL, &scope, NULL, 0, &cached) !=
      KIRINO_INVALID_DATA)
    return 12;
  if (kirino_mmt_application_projection_cache_directory(NULL, &scope, NULL, 0, &cached) !=
      KIRINO_INVALID_DATA)
    return 13;
  if (kirino_mmt_application_projection_is_directory_current(NULL, NULL) ||
      kirino_mmt_application_data_is_directory_current(NULL, NULL) ||
      kirino_mmt_application_projection_resource_revision(NULL))
    return 14;
  if (kirino_mmt_application_directory_cache_resource(NULL, path, sizeof(path) - 1, &resource) !=
      KIRINO_INVALID_DATA)
    return 15;
  KirinoInformationBytes *copied = NULL;
  if (kirino_mmt_application_directory_snapshot_reserve_copied_bytes(NULL, 1, &copied) !=
          KIRINO_INVALID_DATA ||
      copied)
    return 16;
  kirino_mmt_application_directory_snapshot_retain(NULL);
  kirino_mmt_application_directory_snapshot_release(NULL);
  kirino_mmt_application_directory_cache_retain(NULL);
  kirino_mmt_application_directory_cache_release(NULL);
  kirino_mmt_application_snapshot_release(snapshot);
  kirino_mmt_application_snapshot_release(snapshot);
  KirinoMMTApplicationLayoutView layout = {0};
  layout.has_background_color = true; /* Explicit black is distinct from absent. */
  if (!layout.has_background_color || layout.background_color_rgb != 0)
    return 7;
  return 0;
}
