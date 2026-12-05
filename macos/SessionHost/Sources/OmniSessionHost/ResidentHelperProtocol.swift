import CoreFoundation
import Foundation

extension ResidentHelperHost {
    public struct VoiceProfile: Sendable, Equatable {
        public var referenceAudio: URL
        public var promptCache: URL?
        public var promptBundleDirectory: URL?

        public init(referenceAudio: URL, promptCache: URL? = nil, promptBundleDirectory: URL? = nil) {
            self.referenceAudio = referenceAudio
            self.promptCache = promptCache
            self.promptBundleDirectory = promptBundleDirectory
        }
    }

    public struct VoiceDetail: Sendable, Equatable {
        public let referenceAudioPath: String
        public let promptSource: String
        public let transitionMs: Double?
        public let footprintBytes: UInt64?

        public static func parse(_ fields: [String: Any]) -> Self? {
            guard jsonInt(fields["v"]) == 1, fields["event"] as? String == "voice_state",
                  let path = fields["reference_audio_path"] as? String, path.hasPrefix("/"),
                  let source = fields["prompt_source"] as? String,
                  ["default", "prompt_cache", "prompt_bundle"].contains(source) else { return nil }
            return Self(referenceAudioPath: path, promptSource: source,
                        transitionMs: jsonDouble(fields["ms_transition"]),
                        footprintBytes: jsonUInt64(fields["footprint_bytes"]))
        }
    }

    public enum VisionTier: String, Sendable, Equatable {
        case audioOnly = "audio_only"
        case throttled
        case full
    }

    public enum PressureLevel: String, Sendable, Equatable {
        case nominal, fair, serious, critical
    }

    public enum VisionFrameStatus: String, Sendable, Equatable {
        case encoded
        case skippedThrottled = "skipped_throttled"
        case skippedAudioOnly = "skipped_audio_only"
    }

    public enum VisionReason: String, Sendable, Equatable {
        case user
        case speakThrottle = "speak_throttle", speakRestore = "speak_restore"
        case idleUnload = "idle_unload", idleReload = "idle_reload"
        case pressureFair = "pressure_fair", pressureSerious = "pressure_serious"
        case pressureCritical = "pressure_critical", pressureRecover = "pressure_recover"
    }

    public struct VisionPolicy: Sendable, Equatable {
        public var autoThrottleWhileSpeaking: Bool
        public var throttledStride: Int
        public var idleUnloadUnits: UInt32

        public init(autoThrottleWhileSpeaking: Bool = false, throttledStride: Int = 3, idleUnloadUnits: UInt32 = 0) {
            self.autoThrottleWhileSpeaking = autoThrottleWhileSpeaking
            self.throttledStride = throttledStride
            self.idleUnloadUnits = idleUnloadUnits
        }
    }

    public struct VisionDetail: Sendable, Equatable {
        public let visionLoaded: Bool
        public let effectiveTier: VisionTier
        public let effectiveStride: Int
        // Absent on F1-1a Helpers; do not infer user intent from the effective tier.
        public let requestedTier: VisionTier?
        public let requestedStride: Int?
        public let pressure: PressureLevel?
        public let reason: VisionReason?
        public let pending: Bool

        public static func parse(_ fields: [String: Any]) -> Self? {
            guard jsonInt(fields["v"]) == 1, let kind = fields["event"] as? String,
                  kind == "vision_state" || kind == "status",
                  let loaded = jsonBool(fields["vision_loaded"]),
                  let tier = (fields["effective_tier"] ?? fields["tier"] ?? fields["vision_tier"]) as? String,
                  let effectiveTier = VisionTier(rawValue: tier),
                  let stride = jsonInt(fields["stride"] ?? fields["vision_stride"]) else { return nil }
            return Self(visionLoaded: loaded, effectiveTier: effectiveTier, effectiveStride: stride,
                        requestedTier: (fields["requested_tier"] as? String).flatMap(VisionTier.init(rawValue:)),
                        requestedStride: jsonInt(fields["requested_stride"]),
                        pressure: (fields["pressure"] as? String).flatMap(PressureLevel.init(rawValue:)),
                        reason: (fields["reason"] as? String).flatMap(VisionReason.init(rawValue:)),
                        pending: jsonBool(fields["pending"]) ?? false)
        }
    }

    /// A per-unit UI projection, not a capture controller. Pass only frame
    /// telemetry for the current unit, generation and epoch; nil until known.
    public struct L1VisionIndicator: Sendable, Equatable {
        public let isPreviewActive: Bool
        public let isModelSeeingFrames: Bool
        public let effectiveTier: VisionTier
        public let requestedTier: VisionTier?
        public let visionLoaded: Bool
        public let pressure: PressureLevel?
        public let reason: VisionReason?

        public init(isPreviewActive: Bool, isSessionActive: Bool, vision: VisionDetail, frameStatus: VisionFrameStatus?) {
            self.isPreviewActive = isPreviewActive
            self.isModelSeeingFrames = isSessionActive && vision.visionLoaded && vision.effectiveTier != .audioOnly
                && frameStatus == .encoded
            self.effectiveTier = vision.effectiveTier
            self.requestedTier = vision.requestedTier
            self.visionLoaded = vision.visionLoaded
            self.pressure = vision.pressure
            self.reason = vision.reason
        }
    }

    public struct BundleLoadOptions: Sendable, Equatable {
        public var nCtx: Int32?
        public var nGpuLayers: Int32?
        public var nThreads: Int32?
        public var token2wavDevice: String?
        public var enableVision: Bool

        public init(
            nCtx: Int32? = nil,
            nGpuLayers: Int32? = nil,
            nThreads: Int32? = nil,
            token2wavDevice: String? = nil,
            enableVision: Bool = false
        ) {
            self.nCtx = nCtx
            self.nGpuLayers = nGpuLayers
            self.nThreads = nThreads
            self.token2wavDevice = token2wavDevice
            self.enableVision = enableVision
        }
    }

    public struct SessionOptions: Sendable, Equatable {
        public var sessionId: String
        public var systemPrompt: String?
        public var startupListen: Int32?
        public var kvHighWater: Int32?
        public var kvLowWater: Int32?
        public var overlapEncode: Bool?
        public var listenProbScale: Double?
        public var maxNewSpeakTokensPerChunk: Int32?
        public var llmTemperature: Double?
        public var ttsTemperature: Double?
        public var visionTier: VisionTier?
        public var visionStride: Int?

        public init(
            sessionId: String,
            systemPrompt: String? = nil,
            startupListen: Int32? = nil,
            kvHighWater: Int32? = nil,
            kvLowWater: Int32? = nil,
            overlapEncode: Bool? = nil,
            listenProbScale: Double? = nil,
            maxNewSpeakTokensPerChunk: Int32? = nil,
            llmTemperature: Double? = nil,
            ttsTemperature: Double? = nil,
            visionTier: VisionTier? = nil,
            visionStride: Int? = nil
        ) {
            self.sessionId = sessionId
            self.systemPrompt = systemPrompt
            self.startupListen = startupListen
            self.kvHighWater = kvHighWater
            self.kvLowWater = kvLowWater
            self.overlapEncode = overlapEncode
            self.listenProbScale = listenProbScale
            self.maxNewSpeakTokensPerChunk = maxNewSpeakTokensPerChunk
            self.llmTemperature = llmTemperature
            self.ttsTemperature = ttsTemperature
            self.visionTier = visionTier
            self.visionStride = visionStride
        }
    }

    public struct RuntimeParams: Sendable, Equatable {
        public var listenProbScale: Double

        public init(listenProbScale: Double) {
            self.listenProbScale = listenProbScale
        }
    }

    public struct KvTelemetry: Sendable, Equatable {
        public let used: Int
        public let capacity: Int
        public let systemPreserved: Int
        public let droppedTurns: Int
        public let droppedUnits: Int
        public let revision: UInt64?
        public let rolledBackUnits: UInt64?
        public let rolledBackTokens: UInt64?

        public init(
            used: Int, capacity: Int, systemPreserved: Int, droppedTurns: Int, droppedUnits: Int,
            revision: UInt64? = nil, rolledBackUnits: UInt64? = nil, rolledBackTokens: UInt64? = nil
        ) {
            self.used = used
            self.capacity = capacity
            self.systemPreserved = systemPreserved
            self.droppedTurns = droppedTurns
            self.droppedUnits = droppedUnits
            self.revision = revision
            self.rolledBackUnits = rolledBackUnits
            self.rolledBackTokens = rolledBackTokens
        }
    }

    public struct UnitMetrics: Sendable, Equatable {
        public let msApm: Double?
        public let msVpm: Double?
        public let msLlmPrefill: Double?
        public let msLlmDecode: Double?
        public let msTts: Double?
        public let msT2wMel: Double?
        public let msT2wVocoder: Double?
        public let msUnitWall: Double?
        public let pendingUnits: Int?
        public let rtf: Double?
        public let visionFrame: VisionFrameStatus?
        public let visionSlices: Int?

        public init(
            msApm: Double? = nil,
            msVpm: Double? = nil,
            msLlmPrefill: Double? = nil,
            msLlmDecode: Double? = nil,
            msTts: Double? = nil,
            msT2wMel: Double? = nil,
            msT2wVocoder: Double? = nil,
            msUnitWall: Double? = nil,
            pendingUnits: Int? = nil,
            rtf: Double? = nil,
            visionFrame: VisionFrameStatus? = nil,
            visionSlices: Int? = nil
        ) {
            self.msApm = msApm
            self.msVpm = msVpm
            self.msLlmPrefill = msLlmPrefill
            self.msLlmDecode = msLlmDecode
            self.msTts = msTts
            self.msT2wMel = msT2wMel
            self.msT2wVocoder = msT2wVocoder
            self.msUnitWall = msUnitWall
            self.pendingUnits = pendingUnits
            self.rtf = rtf
            self.visionFrame = visionFrame
            self.visionSlices = visionSlices
        }
    }

    public struct SessionSummaryMetrics: Sendable, Equatable {
        public let totalUnits, speakUnits, listenUnits, listenWithTailUnits: UInt64?
        public let droppedTurns, droppedUnits, kvPeakUsed: UInt64?
        public let firstPcmMs, decisionP50Ms, decisionP95Ms, unitTotalP50Ms, unitTotalP95Ms: Double?
    }

    public enum PipelineStage: String, Sendable, Equatable {
        case encode
        case llm
        case tts
        case t2w
    }

    public enum DecisionKind: String, Sendable, Equatable {
        case listen
        case speak
        case listenWithTail = "listen_with_tail"
    }

    public enum ControlEvent: Sendable, Equatable {
        case hello(captureRate: Int, playbackRate: Int)
        case bundleLoading(stage: String, progress: Double?)
        case bundleReady(footprintBytes: UInt64?)
        case bundleUnloaded(footprintBytes: UInt64?)
        case status(
            bundleLoaded: Bool, sessionActive: Bool, generation: UInt64, footprintBytes: UInt64?,
            visionLoaded: Bool? = nil, visionTier: VisionTier? = nil, visionStride: Int? = nil
        )
        case visionState(
            generation: UInt64?, sessionId: String?, visionLoaded: Bool, tier: VisionTier?, stride: Int?,
            msTransition: Double?, footprintBytes: UInt64?, pending: Bool = false
        )
        case sessionReady(generation: UInt64, sessionId: String, epoch: UInt64, kv: KvTelemetry?, footprintBytes: UInt64?)
        case inputCredit(generation: UInt64, sessionId: String, epoch: UInt64, nextUnitSeq: UInt64, prefetch: Bool)
        case inputIdle(generation: UInt64, sessionId: String, epoch: UInt64, nextUnitSeq: UInt64)
        case stage(generation: UInt64, sessionId: String, epoch: UInt64, unitSeq: UInt64, stage: PipelineStage)
        case decision(
            generation: UInt64,
            sessionId: String,
            epoch: UInt64,
            unitSeq: UInt64,
            decision: DecisionKind,
            text: String,
            kv: KvTelemetry?,
            metrics: UnitMetrics?
        )
        case unitMetrics(
            generation: UInt64, sessionId: String, epoch: UInt64, unitSeq: UInt64, metrics: UnitMetrics, footprintBytes: UInt64?
        )
        case interrupted(generation: UInt64, sessionId: String, epoch: UInt64)
        case playbackAcked(generation: UInt64, unitSeq: UInt64, epoch: UInt64, playedFrames: UInt64)
        case forceListenChanged(generation: UInt64, sessionId: String, epoch: UInt64, enabled: Bool)
        case runtimeParamsUpdated(generation: UInt64, listenProbScale: Double)
        case suspended(generation: UInt64, sessionId: String, epoch: UInt64, kv: KvTelemetry?)
        case resumed(generation: UInt64, sessionId: String, epoch: UInt64, kv: KvTelemetry?, footprintBytes: UInt64?)
        case closed(
            generation: UInt64, sessionId: String, epoch: UInt64, admitted: UInt64, committed: UInt64, aborted: Bool,
            summaryMetrics: SessionSummaryMetrics?, footprintBytes: UInt64?
        )
        case faulted(generation: UInt64?, sessionId: String?, epoch: UInt64?, life: String, reason: String)
        case rejected(generation: UInt64?, op: String, reason: String)
        case bye

        public static func parse(_ dict: [String: Any]) -> ControlEvent? {
            guard jsonInt(dict["v"]) == 1, let kind = dict["event"] as? String else { return nil }
            let footprint = jsonUInt64(dict["footprint_bytes"])
            switch kind {
            case "hello":
                guard let cap = jsonInt(dict["capture_rate"]), let play = jsonInt(dict["playback_rate"]) else { return nil }
                return .hello(captureRate: cap, playbackRate: play)
            case "bundle_loading":
                guard let stage = dict["stage"] as? String else { return nil }
                let progress = jsonDouble(dict["progress"]).flatMap { (0...1).contains($0) ? $0 : nil }
                return .bundleLoading(stage: stage, progress: progress)
            case "bundle_ready":
                return .bundleReady(footprintBytes: footprint)
            case "bundle_unloaded":
                return .bundleUnloaded(footprintBytes: footprint)
            case "status":
                guard let loaded = jsonBool(dict["bundle_loaded"]), let active = jsonBool(dict["session_active"]),
                      let gen = jsonUInt64(dict["generation"]) else { return nil }
                return .status(
                    bundleLoaded: loaded, sessionActive: active, generation: gen, footprintBytes: footprint,
                    visionLoaded: jsonBool(dict["vision_loaded"]),
                    visionTier: (dict["vision_tier"] as? String).flatMap(VisionTier.init(rawValue:)),
                    visionStride: jsonInt(dict["vision_stride"])
                )
            case "vision_state":
                guard let loaded = jsonBool(dict["vision_loaded"]) else { return nil }
                return .visionState(
                    generation: jsonUInt64(dict["generation"]), sessionId: dict["session_id"] as? String,
                    visionLoaded: loaded, tier: (dict["tier"] as? String).flatMap(VisionTier.init(rawValue:)),
                    stride: jsonInt(dict["stride"]), msTransition: jsonDouble(dict["ms_transition"]),
                    footprintBytes: footprint, pending: jsonBool(dict["pending"]) ?? false
                )
            case "session_ready":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]) else { return nil }
                return .sessionReady(generation: gen, sessionId: sid, epoch: epoch, kv: parseKv(dict["kv"]), footprintBytes: footprint)
            case "input_credit":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let seq = jsonUInt64(dict["next_unit_seq"]),
                      let prefetch = jsonBool(dict["prefetch"]) else { return nil }
                return .inputCredit(generation: gen, sessionId: sid, epoch: epoch, nextUnitSeq: seq, prefetch: prefetch)
            case "input_idle":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let seq = jsonUInt64(dict["next_unit_seq"]) else { return nil }
                return .inputIdle(generation: gen, sessionId: sid, epoch: epoch, nextUnitSeq: seq)
            case "stage":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let seq = jsonUInt64(dict["unit_seq"]),
                      let rawStage = dict["stage"] as? String,
                      let stage = PipelineStage(rawValue: rawStage) else { return nil }
                return .stage(generation: gen, sessionId: sid, epoch: epoch, unitSeq: seq, stage: stage)
            case "decision":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let seq = jsonUInt64(dict["unit_seq"]),
                      let rawDecision = dict["decision"] as? String,
                      let decision = DecisionKind(rawValue: rawDecision),
                      let text = dict["text"] as? String else { return nil }
                return .decision(
                    generation: gen, sessionId: sid, epoch: epoch, unitSeq: seq,
                    decision: decision, text: text,
                    kv: parseKv(dict["kv"]), metrics: parseMetrics(dict["metrics"])
                )
            case "unit_metrics":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let seq = jsonUInt64(dict["unit_seq"]),
                      let metrics = parseMetrics(dict["metrics"]) else { return nil }
                return .unitMetrics(generation: gen, sessionId: sid, epoch: epoch, unitSeq: seq, metrics: metrics, footprintBytes: footprint)
            case "playback_acked":
                guard let gen = jsonUInt64(dict["generation"]), let seq = jsonUInt64(dict["unit_seq"]),
                      let epoch = jsonUInt64(dict["epoch"]), let frames = jsonUInt64(dict["played_frames"]) else { return nil }
                return .playbackAcked(generation: gen, unitSeq: seq, epoch: epoch, playedFrames: frames)
            case "interrupted":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]) else { return nil }
                return .interrupted(generation: gen, sessionId: sid, epoch: epoch)
            case "force_listen":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let enabled = jsonBool(dict["enabled"]) else { return nil }
                return .forceListenChanged(generation: gen, sessionId: sid, epoch: epoch, enabled: enabled)
            case "runtime_params":
                guard let gen = jsonUInt64(dict["generation"]),
                      let scale = jsonDouble(dict["listen_prob_scale"]) else { return nil }
                return .runtimeParamsUpdated(generation: gen, listenProbScale: scale)
            case "suspended":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]) else { return nil }
                return .suspended(generation: gen, sessionId: sid, epoch: epoch, kv: parseKv(dict["kv"]))
            case "resumed":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]) else { return nil }
                return .resumed(generation: gen, sessionId: sid, epoch: epoch, kv: parseKv(dict["kv"]), footprintBytes: footprint)
            case "closed":
                guard let gen = jsonUInt64(dict["generation"]),
                      let sid = dict["session_id"] as? String,
                      let epoch = jsonUInt64(dict["epoch"]),
                      let admitted = jsonUInt64(dict["admitted"]),
                      let committed = jsonUInt64(dict["committed"]),
                      let aborted = jsonBool(dict["aborted"]) else { return nil }
                return .closed(
                    generation: gen, sessionId: sid, epoch: epoch,
                    admitted: admitted, committed: committed, aborted: aborted,
                    summaryMetrics: parseSummary(dict["summary_metrics"]), footprintBytes: footprint
                )
            case "faulted":
                guard let life = dict["life"] as? String,
                      let reason = dict["reason"] as? String else { return nil }
                return .faulted(
                    generation: jsonUInt64(dict["generation"]),
                    sessionId: dict["session_id"] as? String,
                    epoch: jsonUInt64(dict["epoch"]),
                    life: life,
                    reason: reason
                )
            case "rejected":
                guard let op = dict["op"] as? String,
                      let reason = dict["reason"] as? String else { return nil }
                return .rejected(generation: jsonUInt64(dict["generation"]), op: op, reason: reason)
            case "bye":
                return .bye
            default:
                return nil
            }
        }
    }

    public func loadBundle(
        modelDirectory: ModelDirectoryBookmark,
        modelFilename: String,
        referenceAudio: URL,
        options: BundleLoadOptions = BundleLoadOptions()
    ) throws {
        guard referenceAudio.isFileURL else { throw Failure.invalidState }
        var fields: [String: Any] = [
            "model_directory_bookmark": modelDirectory.data.base64EncodedString(),
            "model_filename": modelFilename,
            "reference_audio_path": referenceAudio.path,
        ]
        applyBundleOptions(options, to: &fields)
        try send("load_bundle", fields: fields)
    }

    public func loadBundle(
        modelPath: URL,
        referenceAudio: URL,
        options: BundleLoadOptions = BundleLoadOptions()
    ) throws {
        guard modelPath.isFileURL, referenceAudio.isFileURL else { throw Failure.invalidState }
        var fields: [String: Any] = [
            "model_path": modelPath.path,
            "reference_audio_path": referenceAudio.path,
        ]
        applyBundleOptions(options, to: &fields)
        try send("load_bundle", fields: fields)
    }

    public func unloadBundle() throws { try send("unload_bundle") }
    public func getStatus() throws { try send("get_status") }
    public func setVision(enabled: Bool) throws { try send("set_vision", fields: ["enabled": enabled]) }
    public func setVisionTier(_ tier: VisionTier, stride: Int? = nil) throws {
        var fields: [String: Any] = ["tier": tier.rawValue]
        if let stride { fields["stride"] = stride }
        try send("set_vision_tier", fields: fields)
    }

    public func setVisionPolicy(_ policy: VisionPolicy) throws {
        try send("set_vision_policy", fields: ["auto_throttle_while_speaking": policy.autoThrottleWhileSpeaking,
                                               "throttled_stride": policy.throttledStride,
                                               "idle_unload_units": policy.idleUnloadUnits])
    }
    public func setPressure(_ level: PressureLevel) throws {
        try send("set_pressure", fields: ["level": level.rawValue])
    }

    public func createSession(_ options: SessionOptions) throws {
        var fields: [String: Any] = ["session_id": options.sessionId]
        if let v = options.systemPrompt { fields["system_prompt"] = v }
        if let v = options.startupListen { fields["startup_listen"] = Int(v) }
        if let v = options.kvHighWater { fields["kv_high_water"] = Int(v) }
        if let v = options.kvLowWater { fields["kv_low_water"] = Int(v) }
        if let v = options.overlapEncode { fields["overlap_encode"] = v }
        if let v = options.listenProbScale { fields["listen_prob_scale"] = v }
        if let v = options.maxNewSpeakTokensPerChunk { fields["max_new_speak_tokens_per_chunk"] = Int(v) }
        if let v = options.llmTemperature { fields["llm_temperature"] = v }
        if let v = options.ttsTemperature { fields["tts_temperature"] = v }
        if let v = options.visionTier { fields["vision_tier"] = v.rawValue }
        if let v = options.visionStride { fields["vision_stride"] = v }
        try send("create_session", fields: fields)
    }

    public func interrupt() throws { try send("interrupt") }
    /// Report cumulative rendered frames for this unit before interrupting its epoch.
    /// Callers must discard late render callbacks from older sessions or Helper processes.
    public func ackPlayback(unitSeq: UInt64, epoch: UInt64, playedFrames: UInt64) throws {
        try send("ack_playback", fields: ["unit_seq": unitSeq, "epoch": epoch, "played_frames": playedFrames])
    }
    public func suspend() throws { try send("suspend") }
    public func resume() throws { try send("resume") }
    public func setForceListen(_ enabled: Bool) throws { try send(enabled ? "force_listen_on" : "force_listen_off") }
    public func updateRuntimeParams(_ params: RuntimeParams) throws {
        try send("update_runtime_params", fields: ["listen_prob_scale": params.listenProbScale])
    }
    public func finish() throws { try send("finish") }
    public func abort() throws { try send("abort") }
    public func shutdown() throws { try send("shutdown") }
}

extension ResidentHelperHost.Event {
    public var decodedControl: ResidentHelperHost.ControlEvent? {
        guard case .control(let fields) = self else { return nil }
        return ResidentHelperHost.ControlEvent.parse(fields)
    }

    /// Extended typed vision telemetry, without changing the existing ControlEvent case shapes.
    public var visionDetail: ResidentHelperHost.VisionDetail? {
        guard case .control(let fields) = self else { return nil }
        return ResidentHelperHost.VisionDetail.parse(fields)
    }

    /// Available for voice_state without adding a ControlEvent case.
    public var voiceDetail: ResidentHelperHost.VoiceDetail? {
        guard case .control(let fields) = self else { return nil }
        return ResidentHelperHost.VoiceDetail.parse(fields)
    }

    /// A consistent KV checkpoint, when present (including a quiescent interrupt).
    public var kvTelemetry: ResidentHelperHost.KvTelemetry? {
        guard case .control(let fields) = self else { return nil }
        return parseKv(fields["kv"])
    }
}

private func applyBundleOptions(_ options: ResidentHelperHost.BundleLoadOptions, to fields: inout [String: Any]) {
    if let v = options.nCtx { fields["n_ctx"] = Int(v) }
    if let v = options.nGpuLayers { fields["n_gpu_layers"] = Int(v) }
    if let v = options.nThreads { fields["n_threads"] = Int(v) }
    if let v = options.token2wavDevice { fields["token2wav_device"] = v }
    if options.enableVision { fields["enable_vision"] = true }
}

private func jsonBool(_ value: Any?) -> Bool? {
    guard let num = value as? NSNumber, CFGetTypeID(num as CFTypeRef) == CFBooleanGetTypeID() else { return nil }
    return num.boolValue
}

private func jsonInt(_ value: Any?) -> Int? {
    guard let num = value as? NSNumber, CFGetTypeID(num as CFTypeRef) != CFBooleanGetTypeID() else { return nil }
    let v = num.intValue
    return Double(v) == num.doubleValue ? v : nil
}

private func jsonUInt64(_ value: Any?) -> UInt64? {
    guard let num = value as? NSNumber, CFGetTypeID(num as CFTypeRef) != CFBooleanGetTypeID() else { return nil }
    return num as? UInt64
}

private func jsonDouble(_ value: Any?) -> Double? {
    guard let num = value as? NSNumber, CFGetTypeID(num as CFTypeRef) != CFBooleanGetTypeID() else { return nil }
    let d = num.doubleValue
    return d.isFinite ? d : nil
}

private func parseKv(_ value: Any?) -> ResidentHelperHost.KvTelemetry? {
    guard let dict = value as? [String: Any],
          let used = jsonInt(dict["kv_used"]),
          let capacity = jsonInt(dict["kv_capacity"]),
          let preserved = jsonInt(dict["kv_system_preserved"]),
          let turns = jsonInt(dict["dropped_turns"]),
          let units = jsonInt(dict["dropped_units"]) else { return nil }
    return ResidentHelperHost.KvTelemetry(
        used: used, capacity: capacity, systemPreserved: preserved, droppedTurns: turns, droppedUnits: units,
        revision: jsonUInt64(dict["kv_revision"]), rolledBackUnits: jsonUInt64(dict["rolled_back_units"]),
        rolledBackTokens: jsonUInt64(dict["rolled_back_tokens"])
    )
}

private func parseMetrics(_ value: Any?) -> ResidentHelperHost.UnitMetrics? {
    guard let dict = value as? [String: Any] else { return nil }
    return ResidentHelperHost.UnitMetrics(
        msApm: jsonDouble(dict["ms_apm"]),
        msVpm: jsonDouble(dict["ms_vpm"]),
        msLlmPrefill: jsonDouble(dict["ms_llm_prefill"]),
        msLlmDecode: jsonDouble(dict["ms_llm_decode"]),
        msTts: jsonDouble(dict["ms_tts"]),
        msT2wMel: jsonDouble(dict["ms_t2w_mel"]),
        msT2wVocoder: jsonDouble(dict["ms_t2w_vocoder"]),
        msUnitWall: jsonDouble(dict["ms_unit_wall"]),
        pendingUnits: jsonInt(dict["pending_units"]),
        rtf: jsonDouble(dict["rtf"]),
        visionFrame: (dict["vision_frame"] as? String).flatMap(ResidentHelperHost.VisionFrameStatus.init(rawValue:)),
        visionSlices: jsonInt(dict["vision_slices"])
    )
}

private func parseSummary(_ value: Any?) -> ResidentHelperHost.SessionSummaryMetrics? {
    guard let dict = value as? [String: Any] else { return nil }
    return ResidentHelperHost.SessionSummaryMetrics(
        totalUnits: jsonUInt64(dict["total_units"]),
        speakUnits: jsonUInt64(dict["speak_units"]),
        listenUnits: jsonUInt64(dict["listen_units"]),
        listenWithTailUnits: jsonUInt64(dict["listen_with_tail_units"]),
        droppedTurns: jsonUInt64(dict["dropped_turns"]),
        droppedUnits: jsonUInt64(dict["dropped_units"]),
        kvPeakUsed: jsonUInt64(dict["kv_peak_used"]),
        firstPcmMs: jsonDouble(dict["first_pcm_ms"]),
        decisionP50Ms: jsonDouble(dict["decision_p50_ms"]),
        decisionP95Ms: jsonDouble(dict["decision_p95_ms"]),
        unitTotalP50Ms: jsonDouble(dict["unit_total_p50_ms"]),
        unitTotalP95Ms: jsonDouble(dict["unit_total_p95_ms"])
    )
}
