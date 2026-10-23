// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer
import SwiftUI
import UniformTypeIdentifiers

extension PlayerModel {
  func refreshDVR() async {
    guard let owner = await session?.dvrSession else {
      dvrSnapshot = nil
      return
    }
    dvrSnapshot = try? await owner.snapshot()
    if selectedDVRRange >= (dvrSnapshot?.ranges.count ?? 0) { selectedDVRRange = 0 }
  }
  func enterDVR() async {
    guard let session, let owner = await session.dvrSession else { return }
    do {
      dvrSnapshot = try await session.enterDVR(owner)
      status = "DVR paused"
    } catch { status = String(describing: error) }
  }
  func playDVRRange() async {
    await refreshDVR()
    guard let session, let owner = await session.dvrSession,
      let snapshot = dvrSnapshot, snapshot.ranges.indices.contains(selectedDVRRange)
    else { return }
    do {
      let result = try await session.playDVR(owner, at: snapshot.ranges[selectedDVRRange].begin)
      status = "DVR at \(Double(result.actual.time.value) / Double(result.actual.time.timescale)) s"
    } catch { status = String(describing: error) }
  }
  func returnLive(_ mode: DVRReturnMode) async {
    do {
      let result = try await session?.returnToLive(mode: mode)
      status = "Live return: \(String(describing: result?.reason))"
    } catch { status = String(describing: error) }
    await refreshDVR()
  }
  func saveTS(in folder: URL) async {
    let access = folder.startAccessingSecurityScopedResource()
    defer { if access { folder.stopAccessingSecurityScopedResource() } }
    guard let owner = await session?.dvrSession else { return }
    let destination = folder.appendingPathComponent("kirino-\(UUID().uuidString).ts")
    do {
      let job: TSWriteJob
      if saveRecording {
        job = try await owner.record(from: .liveEdge, to: destination)
        recordingJob = job
      } else {
        await refreshDVR()
        guard let snapshot = dvrSnapshot, snapshot.ranges.indices.contains(selectedDVRRange) else {
          return
        }
        job = try await owner.export(snapshot.ranges[selectedDVRRange], to: destination)
      }
      let result = await job.result()
      if recordingJob === job { recordingJob = nil }
      storageSummary =
        "\(result.destination.lastPathComponent): \(result.fileSize) bytes; end \(result.end.rawValue); partial \(result.partialFile); errno \(result.ioErrno)"
    } catch { storageSummary = String(describing: error) }
  }
}

struct DVRControls: View {
  @Bindable var model: PlayerModel
  var body: some View {
    VStack(alignment: .leading) {
      HStack {
        TextField(
          "Past buffer (bytes, 0 disables DVR)", value: $model.pastBufferBytes, format: .number)
        TextField("Future buffer (bytes)", value: $model.futureBufferBytes, format: .number)
      }.textFieldStyle(.roundedBorder)
      if let snapshot = model.dvrSnapshot {
        Text(
          "DVR: \(String(describing: snapshot.window)); reason \(snapshot.reason.rawValue); \(snapshot.usedBytes) resident bytes, \(snapshot.reservedBytes) charged"
        )
        Picker("Stored range", selection: $model.selectedDVRRange) {
          ForEach(snapshot.ranges.indices, id: \.self) { index in
            Text("Range \(index + 1)").tag(index)
          }
        }
        HStack {
          Button("Start DVR") { Task { await model.enterDVR() } }
            .disabled(snapshot.window != .rolling)
          Button("Play stored range") { Task { await model.playDVRRange() } }
            .disabled(snapshot.ranges.isEmpty)
          Button("Finish DVR") { Task { await model.returnLive(.immediate) } }
        }
        Picker("Live return", selection: $model.catchUpReturn) {
          Text("Immediate").tag(false)
          Text("Catch up 2×").tag(true)
        }.pickerStyle(.segmented)
        Button("Return to live") {
          Task { await model.returnLive(model.catchUpReturn ? .catchUp(rate: 2) : .immediate) }
        }
        .disabled(snapshot.window == .sealed && model.catchUpReturn)
        HStack {
          Button("Export range TS") {
            model.saveRecording = false
            model.chooseTSFolder = true
          }
          Button("Record received TS") {
            model.saveRecording = true
            model.chooseTSFolder = true
          }
          .disabled(model.recordingJob != nil)
          Button("Finish recording") { Task { try? await model.recordingJob?.finish() } }
            .disabled(model.recordingJob == nil)
          Button("Cancel recording") { Task { await model.recordingJob?.cancel() } }
            .disabled(model.recordingJob == nil)
        }
      } else {
        Text(
          model.pastBufferBytes == 0
            ? "DVR disabled" : "DVR is available for live HTTP; recording HTTP uses its past cache."
        )
      }
      Text(
        "Remote cache: \(String(describing: model.catalog?.capabilities.recordingCache ?? .inactive))"
      )
      Text(model.storageSummary).font(.caption)
    }.fileImporter(isPresented: $model.chooseTSFolder, allowedContentTypes: [.folder]) { result in
      switch result {
      case .success(let folder): Task { await model.saveTS(in: folder) }
      case .failure(let error): model.storageSummary = String(describing: error)
      }
    }
  }
}
