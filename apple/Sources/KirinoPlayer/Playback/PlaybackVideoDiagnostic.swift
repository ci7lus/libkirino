// SPDX-License-Identifier: MPL-2.0
#if DEBUG
  import Foundation

  public struct PlaybackVideoDiagnosticScope: Sendable, Equatable, Codable {
    public internal(set) var generation: UInt64 = 0
    public internal(set) var epoch: UInt64 = 0
    public internal(set) var nativeEpoch: UInt64?
    public internal(set) var videoRevision: UInt64 = 0
    public internal(set) var routeRevision: UInt64 = 0
  }

  public enum PlaybackVideoDiagnosticEligibility: String, Sendable, Equatable, Codable, CaseIterable
  {
    case eligible, idle, preparing, startup, paused, buffering, seeking
    case zeroRate, inactiveOutput, videoUnavailable, recovering, frozen, ended
  }

  public enum PlaybackVideoStallStage: String, Sendable, Equatable, Codable {
    case workerProgressUnavailable, videoProductionNotAdvancing
    case lateVideoDiscard, normalOutputNotAccepting, outputObservationUnavailable
  }

  public enum PlaybackVideoDiagnosticResolution: Sendable, Equatable, Codable {
    case progressResumed, scopeChanged, comparisonReset
    case becameIneligible(PlaybackVideoDiagnosticEligibility)
  }

  public enum PlaybackVideoDiagnosticTrigger: Sendable, Equatable, Codable {
    case suspected(PlaybackVideoStallStage)
    case resolved(PlaybackVideoDiagnosticResolution)
    case checkpoint, stopped, failed, sourceReplaced, liveRecovery
  }

  public struct PlaybackVideoDiagnosticEpisode: Sendable, Equatable, Codable {
    public let firstStage: PlaybackVideoStallStage
    public internal(set) var latestStage: PlaybackVideoStallStage
    public let startedAt: UInt64
  }

  public struct PlaybackVideoWorkerSnapshot: Sendable, Equatable, Codable {
    public internal(set) var observedAt: UInt64
    public internal(set) var generation: UInt64 = 0
    public internal(set) var nativeEpoch: UInt64 = 0
    public internal(set) var inputBytes: UInt64 = 0
    public internal(set) var producedVideo: UInt64 = 0
    public internal(set) var producedAudio: UInt64 = 0
    public internal(set) var discardedVideo: UInt64 = 0
    public internal(set) var invalidData: UInt64 = 0
    public internal(set) var videoOverflows: UInt64 = 0
    public internal(set) var recoveryLimits: UInt64 = 0
    public internal(set) var videoPacketBytes = 0
    public internal(set) var audioPacketBytes = 0
    public internal(set) var videoPacketCount = 0
    public internal(set) var audioPacketCount = 0
    public internal(set) var pendingVideoInput = false
    public internal(set) var kdIntervals = 0
    public internal(set) var videoDrained = false
  }

  public struct PlaybackVideoOutputSnapshot: Sendable, Equatable, Codable {
    public internal(set) var observedAt: UInt64
    public internal(set) var epoch: UInt64 = 0
    public internal(set) var videoRevision: UInt64 = 0
    public internal(set) var ready: Bool?
    public internal(set) var status: String?
    public internal(set) var requiresFlush: Bool?
    public internal(set) var errorDomain: String?
    public internal(set) var errorCode: Int?
    public internal(set) var enqueueObservedAt: UInt64?
    public internal(set) var enqueueOutcome: String?
    public internal(set) var flushing = false
    public internal(set) var rate: Double?
    public internal(set) var clockSeconds: Double?
    public internal(set) var displayedSampleSerial: UInt64?
    public internal(set) var displayedPTS: Double?
    public internal(set) var displayUnavailable: String?
  }

  public struct PlaybackVideoInputSnapshot: Sendable, Equatable, Codable {
    public internal(set) var observedAt: UInt64
    public internal(set) var sourceKind: String
    public internal(set) var readMode: String?
    public internal(set) var phase: String?
    public internal(set) var connectionRevision: UInt64?
    public internal(set) var transportBytes: UInt64?
    public internal(set) var acceptedBytes: UInt64?
    public internal(set) var bufferedBytes: Int?
    public internal(set) var capacityBytes: Int?
    public internal(set) var waitingReaders: Int?
    public internal(set) var validatedResponse: Bool?
    public internal(set) var playbackQueueBytes: Int?
    public internal(set) var captureQueueBytes: Int?
    public internal(set) var discardedCaptureBytes: Int?
    public internal(set) var reservedBytes: Int?
    public internal(set) var peakReservedBytes: Int?
    public internal(set) var dvrLifecycle: String?
    public internal(set) var captureActive: Bool?
    public internal(set) var receptionRevision: UInt64?
    public internal(set) var playbackReader: PlaybackInputQueueState?
  }

  public struct MediaQueueDiagnosticSnapshot: Sendable, Equatable, Codable {
    public internal(set) var videoCount = 0
    public internal(set) var audioCount = 0
    public internal(set) var videoBytes = 0
    public internal(set) var audioBytes = 0
  }

  public struct PlaybackVideoDiagnosticSample: Sendable, Equatable, Codable {
    public internal(set) var uptimeNanoseconds: UInt64
    public internal(set) var scope = PlaybackVideoDiagnosticScope()
    public internal(set) var eligibility = PlaybackVideoDiagnosticEligibility.idle
    public internal(set) var state = PlaybackState.idle
    public internal(set) var requestedRate: Double = 0
    public internal(set) var effectiveRate: Double = 0
    public internal(set) var normalActivity: String = "active"
    public internal(set) var clockSeconds: Double?
    public internal(set) var clockObservedAt: UInt64?
    public internal(set) var audioSamples: UInt64 = 0
    public internal(set) var audioSubmittedEnd: Double?
    public internal(set) var acceptedVideo: UInt64 = 0
    public internal(set) var lastAcceptedPTS: Double?
    public internal(set) var lastAcceptedEnd: Double?
    public internal(set) var droppedVideo: UInt64 = 0
    public internal(set) var pendingVideoEnd: Double?
    public internal(set) var pending = MediaQueueDiagnosticSnapshot()
    public internal(set) var admission: MediaQueueDiagnosticSnapshot?
    public internal(set) var retainedOutputBytes = 0
    public internal(set) var worker: PlaybackVideoWorkerSnapshot?
    public internal(set) var workerProgressReceivedAt: UInt64?
    public internal(set) var output: PlaybackVideoOutputSnapshot?
    public internal(set) var outputOperationStartedAt: UInt64?
    public internal(set) var input: PlaybackVideoInputSnapshot?
  }

  public struct PlaybackVideoDiagnostic: Sendable, Equatable, Codable {
    public let schemaVersion: Int
    public let sequence: UInt64
    public let trigger: PlaybackVideoDiagnosticTrigger
    public let scope: PlaybackVideoDiagnosticScope
    public let samples: [PlaybackVideoDiagnosticSample]
    public let episode: PlaybackVideoDiagnosticEpisode?
    public internal(set) var overwrittenReports: UInt64 = 0
  }
#endif
