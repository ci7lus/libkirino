// SPDX-License-Identifier: MPL-2.0
#include "mmt/application_data.hpp"
#include "si/si_internal.hpp"

namespace {
template <class T> void retain(T *object) {
  if (object)
    object->references.fetch_add(1, std::memory_order_relaxed);
}

template <class T> void release(T *object) {
  if (object && object->references.fetch_sub(1, std::memory_order_acq_rel) == 1)
    delete object;
}
} // namespace

KirinoStatus kirino_mmt_application_data_create(const KirinoMMTApplicationLimits *limits,
                                                KirinoMMTApplicationData **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  return kirino::api::boundary([&] {
    *out = new KirinoMMTApplicationData(limits ? *limits : KirinoMMTApplicationLimits{});
    return KIRINO_OK;
  });
}

void kirino_mmt_application_data_retain(KirinoMMTApplicationData *data) { retain(data); }

void kirino_mmt_application_data_release(KirinoMMTApplicationData *data) { release(data); }

KirinoStatus kirino_analysis_set_mmt_application_data(KirinoAnalysis *analysis,
                                                      KirinoMMTApplicationData *data,
                                                      KirinoServiceID service) {
  if (!analysis)
    return KIRINO_INVALID_DATA;
  if (!analysis->mmt())
    return KIRINO_UNSUPPORTED;
  return kirino::api::boundary(
      [&] { return analysis->mmt()->set_application_data(data, service); });
}

KirinoStatus kirino_mmt_application_data_read(KirinoMMTApplicationData *data,
                                              const KirinoMMTApplicationCursor *cursor,
                                              KirinoMMTApplicationPage **out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = nullptr;
  if (!data)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] { return data->read(cursor, out); });
}

bool kirino_mmt_application_data_is_current(const KirinoMMTApplicationData *data,
                                            const KirinoMMTApplicationReceipt *receipt) {
  return data && receipt && data->is_current(*receipt);
}

const KirinoMMTApplicationPageView *
kirino_mmt_application_page_view(const KirinoMMTApplicationPage *page) {
  return page ? &page->view : nullptr;
}

void kirino_mmt_application_page_retain(KirinoMMTApplicationPage *page) { retain(page); }

void kirino_mmt_application_page_release(KirinoMMTApplicationPage *page) { release(page); }

KirinoStatus kirino_mmt_application_data_resource(KirinoMMTApplicationData *data,
                                                  const KirinoMMTApplicationResourceScope *scope,
                                                  const uint8_t *path, size_t size,
                                                  KirinoMMTApplicationResourceResult *out) {
  if (!out)
    return KIRINO_INVALID_DATA;
  *out = {};
  if (!data || !scope || !path || !size)
    return KIRINO_INVALID_DATA;
  return kirino::api::boundary([&] {
    return data->read_resource(*scope, {reinterpret_cast<const char *>(path), size}, *out);
  });
}

bool kirino_mmt_application_data_is_resource_current(
    const KirinoMMTApplicationData *data, const KirinoMMTApplicationResourceReceipt *receipt) {
  return data && receipt && data->is_current(*receipt);
}

const KirinoMMTApplicationResourceView *
kirino_mmt_application_resource_view(const KirinoMMTApplicationResource *resource) {
  return resource ? &resource->view : nullptr;
}

void kirino_mmt_application_resource_retain(KirinoMMTApplicationResource *resource) {
  retain(resource);
}

void kirino_mmt_application_resource_release(KirinoMMTApplicationResource *resource) {
  release(resource);
}

void kirino_mmt_application_data_set_wake(KirinoMMTApplicationData *data,
                                          KirinoMMTApplicationWake wake, void *context) {
  if (data)
    data->set_wake(wake, context);
}
