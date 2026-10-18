// SPDX-License-Identifier: MPL-2.0
#include "catalog_internal.hpp"

extern "C" const KirinoMediaCatalogView *kirino_media_catalog_view(const KirinoMediaCatalog *p) {
  return p ? &p->view : nullptr;
}

extern "C" void kirino_media_catalog_retain(KirinoMediaCatalog *p) {
  if (p)
    p->references.fetch_add(1, std::memory_order_relaxed);
}

extern "C" void kirino_media_catalog_release(KirinoMediaCatalog *p) {
  if (p && p->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete p;
}
