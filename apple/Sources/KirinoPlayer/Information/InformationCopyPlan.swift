// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoAppleBridge

// A checked, conservative admission plan includes array capacity, temporary
// conversion overlap, UTF-8 replacement expansion and per-allocation overhead.
struct InformationCopyPlan {
  var bytes = 4096
  mutating func add(_ n: Int) {
    let (v, o) = bytes.addingReportingOverflow(n)
    bytes = o ? Int.max : v
  }
  mutating func array<T>(_ p: UnsafePointer<T>?, _ n: Int) {
    let (v, o) = n.multipliedReportingOverflow(by: MemoryLayout<T>.stride * 4 + 128)
    add(o ? Int.max : v)
  }
  mutating func text(_ t: KirinoSITextView) {
    add(192)
    add(t.raw_size)
    add(t.utf8_size * 3)
  }
  mutating func content<T>(_ type: T.Type, count: Int) {
    let (n, overflow) = count.multipliedReportingOverflow(by: MemoryLayout<T>.stride * 3 + 128)
    add(overflow ? Int.max : n)
  }
  mutating func item(_ i: KirinoSIExtendedItemView) {
    text(i.description)
    text(i.value)
    text(i.joined_value)
  }
  mutating func bytes(_ n: Int) {
    let (value, overflow) = n.multipliedReportingOverflow(by: 4)
    add(overflow ? Int.max : value)
    add(128)
  }
  mutating func transport(_ v: KirinoServiceTransportView) {
    if v.kind == KIRINO_TRANSPORT_MMT {
      context(v.value.mmt.context)
      bytes(v.value.mmt.package_id.size)
    }
  }
  mutating func transport(_ v: KirinoTrackTransportView) {
    if v.kind == KIRINO_TRANSPORT_MMT {
      context(v.value.mmt.context)
      bytes(v.value.mmt.package_id.size)
      bytes(v.value.mmt.asset_id.size)
    }
  }
  mutating func context(_ value: KirinoMMTContextView) {
    if value.kind == KIRINO_MMT_CONTEXT_ORDINARY_UDP {
      content(MMTNetworkFlow.self, count: 1)
      bytes(16)
      bytes(16)
    }
  }
  mutating func subject(_ value: KirinoSISubjectView) {
    if value.kind == KIRINO_TRANSPORT_MMT { context(value.value.mmt.context) }
  }
  mutating func source(_ value: KirinoSISourceView) {
    if value.kind == KIRINO_TRANSPORT_MMT { context(value.value.mmt.context) }
  }
  mutating func event(_ v: KirinoSIEventView) {
    subject(v.subject)
    source(v.source)
    add(MemoryLayout<BroadcastProgram>.stride * 3 + 256)
    content(BroadcastProgramContent.self, count: 1)
    array(v.genres, v.genre_count)
    switch v.subject.kind {
    case KIRINO_TRANSPORT_TS:
      let d = v.details.ts
      array(d.short_events, d.short_event_count)
      for i in buffer(d.short_events, d.short_event_count) {
        text(i.name)
        text(i.text)
      }
      array(d.extended_fragments, d.extended_fragment_count)
      for i in buffer(d.extended_fragments, d.extended_fragment_count) {
        text(i.text)
        array(i.items, i.item_count)
        for j in buffer(i.items, i.item_count) { item(j) }
      }
      array(d.extended_groups, d.extended_group_count)
      for i in buffer(d.extended_groups, d.extended_group_count) {
        array(i.items, i.item_count)
        for j in buffer(i.items, i.item_count) { item(j) }
      }
      array(d.descriptors, d.descriptor_count)
      for i in buffer(d.descriptors, d.descriptor_count) { bytes(i.raw_size) }
    case KIRINO_TRANSPORT_MMT:
      let d = v.details.mmt
      bytes(d.language.size)
      text(d.title)
      text(d.description)
      text(d.extended_description)
      array(d.extended_items, d.extended_item_count)
      for i in buffer(d.extended_items, d.extended_item_count) {
        text(i.description)
        text(i.value)
      }
    default: break
    }
  }

  mutating func clock(_ value: KirinoClockIntervalView) {
    if value.kind == KIRINO_TRANSPORT_MMT { transport(value.value.mmt.service) }
  }
  mutating func clock(_ value: KirinoClockAnchorView) {
    if value.kind == KIRINO_TRANSPORT_MMT {
      bytes(16)
      bytes(16)
    }
  }
  mutating func clock(_ value: KirinoClockPointView) {
    if value.kind == KIRINO_TRANSPORT_MMT { transport(value.value.mmt.track) }
  }

}
