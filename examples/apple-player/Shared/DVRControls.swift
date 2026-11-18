// SPDX-License-Identifier: MPL-2.0
import Foundation
import KirinoPlayer
import SwiftUI
import UniformTypeIdentifiers

extension PlayerModel {
  func refreshDVR() async {
    guard let owner = await session?.dvrSession else {
      dvrSnapshot = nil
      dvrStatus = nil
      return
    }
    dvrStatus = await owner.status()
    dvrSnapshot = try? await owner.snapshot()
    if selectedDVRRange >= (dvrSnapshot?.ranges.count ?? 0) { selectedDVRRange = 0 }
  }
  var canRecordTS: Bool { dvrStatus?.recordingAvailability == .canAttempt }
  func restartDVRReception() async {
    guard let owner = await session?.dvrSession else { return }
    do {
      switch try await owner.restartReception() {
      case .alreadyReceiving: status = "DVR reception is already active"
      case .restarted: status = "DVR reception restarted; previous history positions expired"
      }
    } catch { status = dvrFailureMessage(error) }
    await refreshDVR()
  }
  private func dvrFailureMessage(_ error: Error) -> String {
    let failure: DVRFailure
    if let value = error as? DVRFailure {
      failure = value
    } else if case PlaybackFailure.dvr(let value) = error {
      failure = value
    } else {
      return String(describing: error)
    }
    switch failure.kind {
    case .limit: return "DVR resource limit reached"
    case .noMemory: return "DVR memory allocation failed"
    default:
      switch failure.context.cause {
      case .precondition(.recoveryRequired): return "Restart DVR reception before recording"
      case .precondition(.historyInUse): return "Return to live playback before restarting DVR"
      case .precondition(.recordingsDraining): return "Finish the recording before restarting DVR"
      case .precondition(.inputRecreationRequired): return "Live input ended; reopen live playback"
      default: return String(describing: failure.kind)
      }
    }
  }
  func enterDVR() async {
    guard let session, let owner = await session.dvrSession else { return }
    do {
      dvrSnapshot = try await session.enterDVR(owner)
      status = "DVR paused"
    } catch { status = dvrFailureMessage(error) }
  }
  func playDVRRange() async {
    await refreshDVR()
    guard let session, let owner = await session.dvrSession,
      let snapshot = dvrSnapshot, snapshot.ranges.indices.contains(selectedDVRRange)
    else { return }
    do {
      let result = try await session.playDVR(owner, at: snapshot.ranges[selectedDVRRange].begin)
      status = "DVR at \(Double(result.actual.time.value) / Double(result.actual.time.timescale)) s"
    } catch { status = dvrFailureMessage(error) }
  }
  func returnLive(_ mode: DVRReturnMode) async {
    do {
      let result = try await session?.returnToLive(mode: mode)
      status = "Live return: \(String(describing: result?.reason))"
    } catch { status = dvrFailureMessage(error) }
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
      let outcome =
        switch result.end {
        case .openFailed: "open failed"
        case .writeFailed: "write failed"
        case .flushFailed: "flush failed"
        case .closeFailed: "close failed"
        case .storageSyncFailed: "storage sync failed"
        default: "end \(result.end.rawValue)"
        }
      storageSummary =
        "\(result.destination.lastPathComponent): \(result.fileSize) bytes; \(outcome); partial \(result.partialFile); errno \(result.ioErrno)"
    } catch { storageSummary = dvrFailureMessage(error) }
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
      if let status = model.dvrStatus {
        Text(
          "Reception: \(String(describing: status.lifecycle)); recording: \(String(describing: status.recordingAvailability))"
        )
        Button("Restart DVR reception (clear history)") {
          Task { await model.restartDVRReception() }
        }
        .disabled(
          model.recordingJob != nil || status.readerCount > 0
            || status.recordingAvailability == .blocked(.terminalState)
            || status.recordingAvailability == .blocked(.inputRecreationRequired))
      }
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

        }
      } else {
        Text(
          model.pastBufferBytes == 0
            ? "DVR disabled" : "DVR is available for live HTTP; recording HTTP uses its past cache."
        )
      }
      HStack {
        Button("Record received TS") {
          model.saveRecording = true
          model.chooseTSFolder = true
        }
        .disabled(model.recordingJob != nil || !model.canRecordTS)
        Button("Finish recording") { Task { try? await model.recordingJob?.finish() } }
          .disabled(model.recordingJob == nil)
        Button("Cancel recording") { Task { await model.recordingJob?.cancel() } }
          .disabled(model.recordingJob == nil)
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
