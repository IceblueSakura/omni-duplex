import Darwin
import Foundation

/// Owner of one resident, framed Helper. This does not own the audio device or
/// decide App policy (routing, recording, pressure signal delivery, retry UX).
@MainActor public final class ResidentHelperHost {
    public struct Audio: Sendable {
        public let generation, unitSeq, epoch: UInt64
        public let final: Bool
        public let pcm16le: Data
    }
    public enum Event {
        case control([String: Any])
        case audio(Audio)
        case reaped(status: Int32, clean: Bool, reason: String?)
        case unresponsive(reason: String)
    }
    public enum Failure: LocalizedError {
        case busy, invalidState, invalidFrame, missingCredit, backpressure, pipe(Int32)

        public var errorDescription: String? {
            switch self {
            case .busy: "The local assistant process is already running."
            case .invalidState: "The requested operation is unavailable in the current session state."
            case .invalidFrame: "Received malformed protocol data from the local assistant process."
            case .missingCredit: "No input turn credit is currently available."
            case .backpressure: "Input commands are arriving faster than the local assistant process can accept them."
            case .pipe(let code): "Communication pipe error (\(code))."
            }
        }
    }

    private enum Phase { case starting, idle, loading, unloading, creating, active, pausing, suspended, resuming, closing, stopping }
    private struct Credit { let sequence, epoch: UInt64 }
    private final class Child {
        let id = UUID(), process = Process(), input = Pipe(), output = Pipe()
        let writer = DispatchQueue(label: "omni.resident-helper.stdin")
        let timeout: Double
        var phase = Phase.starting, loaded = false, eof = false, bye = false
        var generation: UInt64?, epoch: UInt64 = 0, credit: Credit?
        var writes = 0
        var deadlineTask: Task<Void, Never>?
        var watchdogDeadline: ContinuousClock.Instant?
        var watchdogReason: String?
        var forced: String?, exit: Int32?
        init(_ timeout: Double) { self.timeout = timeout }
    }

    private var child: Child?
    private let receive: (Event) -> Void
    public var processID: Int32? { child?.process.processIdentifier }
    public init(receive: @escaping (Event) -> Void) { self.receive = receive }

    deinit {
        if let c = child, c.process.isRunning { _ = Darwin.kill(c.process.processIdentifier, SIGKILL) }
    }

    public func launch(executable: URL, log: FileHandle, operationTimeout: Double = 30) throws {
        guard child == nil else { throw Failure.busy }
        guard operationTimeout.isFinite && operationTimeout > 0 && operationTimeout <= 3600 else { throw Failure.invalidState }
        let c = Child(operationTimeout), id = c.id
        let process = c.process, reader = c.output.fileHandleForReading
        guard fcntl(c.input.fileHandleForWriting.fileDescriptor, F_SETNOSIGPIPE, 1) == 0 else { throw Failure.pipe(errno) }
        process.executableURL = executable
        process.arguments = ["--stdio"]
        process.standardInput = c.input
        process.standardOutput = c.output
        process.standardError = log
        process.terminationHandler = { [weak self] process in
            let status = process.terminationStatus
            Task { @MainActor in self?.exited(id, status) }
        }
        try process.run()
        child = c
        arm(c, "startup_timeout")
        Task.detached { [weak self] in
            let fd = reader.fileDescriptor
            do {
                while let frame = try Self.readFrame(fd) {
                    switch frame {
                    case .rawControl(let data):
                        await self?.controlFrame(id, data)
                    case .audio(let audio, let finalFlag):
                        await self?.audioFrame(id, audio, finalFlag: finalFlag)
                    case .malformedAudio:
                        await self?.malformedFrame(id, reason: "invalid_audio_frame")
                    case .malformedControl:
                        await self?.malformedFrame(id, reason: "invalid_control_frame")
                    }
                }
                await self?.endOfPipe(id, malformed: false)
            } catch { await self?.endOfPipe(id, malformed: true) }
        }
    }

    /// In-memory handoff created while the App has access to a user-selected directory.
    public struct ModelDirectoryBookmark {
        let data: Data

        public init(selectedDirectory: URL) throws {
            guard selectedDirectory.isFileURL else { throw Failure.invalidState }
            data = try selectedDirectory.bookmarkData(options: [], includingResourceValuesForKeys: nil, relativeTo: nil)
        }
    }

    /// Select the voice for the next session. Wait for voiceDetail (or rejected) to confirm it.
    public func setVoice(_ profile: VoiceProfile) throws {
        guard profile.referenceAudio.isFileURL,
              profile.promptCache?.isFileURL != false, profile.promptBundleDirectory?.isFileURL != false,
              profile.promptCache == nil || profile.promptBundleDirectory == nil else { throw Failure.invalidState }
        var fields: [String: Any] = ["reference_audio_path": profile.referenceAudio.path]
        if let cache = profile.promptCache { fields["prompt_cache_path"] = cache.path }
        if let bundle = profile.promptBundleDirectory { fields["prompt_bundle_dir"] = bundle.path }
        try send("set_voice", fields: fields)
    }

    /// Fields use the names in helper-protocol.md. The host supplies v/op and
    /// the current generation; callers do not pass process or session tokens.
    public func send(_ op: String, fields: [String: Any] = [:]) throws {
        let c = try writable()
        var body = fields
        body["v"] = 1
        body["op"] = op
        body["generation"] = nil
        let sessionControls = ["ack_playback", "set_vision_tier", "set_vision_policy", "set_pressure"]
        let next: Phase?
        switch (op, c.phase) {
        case ("get_status", _) where c.phase != .stopping: next = nil
        case ("load_bundle", .idle) where !c.loaded: next = .loading
        case ("set_vision", .idle) where c.loaded, ("set_voice", .idle) where c.loaded: next = nil
        case ("unload_bundle", .idle) where c.loaded: next = .unloading
        case ("create_session", .idle) where c.loaded: next = .creating
        case ("shutdown", .idle): next = .stopping
        case ("suspend", .active): next = .pausing
        case ("resume", .suspended): next = .resuming
        case ("finish", .active), ("finish", .suspended), ("abort", .active), ("abort", .suspended): next = .closing
        case (_, let phase) where sessionControls.contains(op) && [.active, .pausing, .suspended].contains(phase): next = nil
        case ("interrupt", .active), ("force_listen_on", .active), ("force_listen_off", .active),
             ("update_runtime_params", .active): next = .active
        default: throw Failure.invalidState
        }
        if next != nil || sessionControls.contains(op), let generation = c.generation {
            body["generation"] = generation
        }
        let payload = try JSONSerialization.data(withJSONObject: body)
        guard payload.count <= 65536 else { throw Failure.invalidFrame }
        var frame = Data(capacity: 5 + payload.count)
        frame.append(contentsOf: repeatElement(0, count: 5))
        frame.append(payload)
        enqueueFramed(c, type: 1, frame: &frame)
        guard let next else { return } // Non-lifecycle controls leave phase, credit and deadline alone.
        c.phase = next
        switch next {
        case .loading, .creating, .unloading, .resuming, .stopping: arm(c, "command_timeout")
        case .pausing, .closing: c.credit = nil; arm(c, next == .pausing ? "suspend_timeout" : "finish_timeout")
        default: break
        }
    }

    public func pushPCM(_ pcm16le: Data, forceListen: Bool = false) throws {
        try pushMedia(pcm16le: pcm16le, forceListen: forceListen)
    }

    public func pushMedia(pcm16le: Data, imageBytes: Data? = nil, forceListen: Bool = false) throws {
        let c = try writable()
        guard pcm16le.count == 32000, (imageBytes?.count ?? 0) <= 4 * 1024 * 1024 else { throw Failure.invalidFrame }
        guard c.phase == .active, let generation = c.generation, let credit = c.credit else { throw Failure.missingCredit }
        var frame = Data(capacity: 5 + 28 + pcm16le.count + (imageBytes?.count ?? 0))
        frame.append(contentsOf: repeatElement(0, count: 5))
        Self.append(generation, to: &frame)
        Self.append(credit.sequence, to: &frame)
        Self.append(credit.epoch, to: &frame)
        Self.append(UInt32(forceListen ? 1 : 0), to: &frame)
        frame.append(pcm16le)
        if let imageBytes { frame.append(imageBytes) }
        enqueueFramed(c, type: 2, frame: &frame)
        c.credit = nil
        arm(c, "operation_timeout")
    }

    public static let maxImageBytes = 4 * 1024 * 1024
    public static let maxTextBytes = 8192
    public static let maxVisionSlices = 9

    /// Spend one input credit on a unit with at least one nonempty modality.
    /// `maxSliceNums` is the tile limit; 0 and 1 select the overview only.
    public func pushUnit(
        pcm16le: Data? = nil,
        imageBytes: Data? = nil,
        maxSliceNums: Int = 1,
        userText: String? = nil,
        forceListen: Bool = false
    ) throws {
        let c = try writable()
        let pcmSize = pcm16le?.count ?? 0, imageSize = imageBytes?.count ?? 0
        let text = (userText ?? "").utf8, textSize = text.count
        guard pcmSize == 0 || pcmSize == 32_000,
              imageSize <= Self.maxImageBytes, (0...Self.maxVisionSlices).contains(maxSliceNums),
              textSize <= Self.maxTextBytes, !text.contains(0),
              pcmSize + imageSize + textSize > 0 else { throw Failure.invalidFrame }
        guard c.phase == .active, let generation = c.generation, let credit = c.credit else { throw Failure.missingCredit }
        var frame = Data(capacity: 5 + 44 + pcmSize + imageSize + textSize)
        frame.append(contentsOf: repeatElement(0, count: 5))
        Self.append(generation, to: &frame)
        Self.append(credit.sequence, to: &frame)
        Self.append(credit.epoch, to: &frame)
        Self.append(UInt32(forceListen ? 1 : 0), to: &frame)
        Self.append(UInt32(maxSliceNums), to: &frame)
        Self.append(UInt32(pcmSize / 2), to: &frame)
        Self.append(UInt32(imageSize), to: &frame)
        Self.append(UInt32(textSize), to: &frame)
        if let pcm16le { frame.append(pcm16le) }
        if let imageBytes { frame.append(imageBytes) }
        frame.append(contentsOf: text)
        enqueueFramed(c, type: 4, frame: &frame)
        c.credit = nil
        arm(c, "operation_timeout")
    }

    /// Force device/process isolation; a new launch is blocked until reaped.
    public func terminate() { if let c = child { force(c, "terminated") } }

    private func writable() throws -> Child {
        guard let c = child, c.forced == nil, c.exit == nil, !c.eof else { throw Failure.invalidState }
        guard c.writes < 8 else { throw Failure.backpressure }
        return c
    }

    private func enqueueFramed(_ c: Child, type: UInt8, frame: inout Data) {
        let bodyCount = UInt32(frame.count - 4)
        frame.withUnsafeMutableBytes { bytes in
            bytes.storeBytes(of: bodyCount.littleEndian, as: UInt32.self)
            bytes[4] = type
        }
        let handle = c.input.fileHandleForWriting, id = c.id, bytes = frame
        c.writes += 1
        c.writer.async { [weak self] in
            // A full pipe or hung Helper must never block the main actor.
            let ok = bytes.withUnsafeBytes { buffer in
                var offset = 0
                while offset < buffer.count {
                    let n = Darwin.write(handle.fileDescriptor, buffer.baseAddress!.advanced(by: offset), buffer.count - offset)
                    if n < 0 && errno == EINTR { continue }
                    if n <= 0 { return false }
                    offset += n
                }
                return true
            }
            Task { @MainActor in
                guard let self, let child = self.child, child.id == id else { return }
                child.writes -= 1
                if !ok { self.force(child, "command_pipe_failure") }
            }
        }
    }

    private func cancelDeadline(_ c: Child) {
        c.watchdogDeadline = nil
        c.watchdogReason = nil
        c.deadlineTask?.cancel()
        c.deadlineTask = nil
    }

    private func arm(_ c: Child, _ reason: String, seconds: Double? = nil) {
        let timeout = seconds ?? c.timeout
        let target = ContinuousClock.now + .nanoseconds(Int64(timeout * 1_000_000_000))
        // Reuse the existing watchdog sleep task whenever extending the deadline with the same task lifecycle.
        if let currentTask = c.deadlineTask, !currentTask.isCancelled,
           let currentDeadline = c.watchdogDeadline, target >= currentDeadline, seconds == nil {
            c.watchdogDeadline = target
            c.watchdogReason = reason
            return
        }
        c.deadlineTask?.cancel()
        c.watchdogDeadline = target
        c.watchdogReason = reason
        c.deadlineTask = Task { [weak self, weak c] in
            while let c, let target = c.watchdogDeadline {
                do { try await Task.sleep(until: target, tolerance: .milliseconds(25), clock: .continuous) }
                catch { return }
                guard let currentDeadline = c.watchdogDeadline else { return }
                if ContinuousClock.now >= currentDeadline { break }
            }
            guard let self, let c, self.child === c, let activeReason = c.watchdogReason else { return }
            c.watchdogDeadline = nil
            c.watchdogReason = nil
            if activeReason == "reap_timeout" {
                self.receive(.unresponsive(reason: c.forced ?? activeReason)) // still owns the child
            } else if activeReason == "pipe_timeout", c.exit != nil {
                c.forced = c.forced ?? activeReason
                c.eof = true
                self.settle(c)
            } else { self.force(c, activeReason) }
        }
    }

    private func force(_ c: Child, _ reason: String) {
        guard c.forced == nil, c.exit == nil else { return }
        c.forced = reason
        if c.process.isRunning { _ = Darwin.kill(c.process.processIdentifier, SIGKILL) }
        arm(c, "reap_timeout", seconds: 1)
    }

    private func malformedFrame(_ id: UUID, reason: String) {
        guard let c = child, c.id == id, c.forced == nil else { return }
        force(c, reason)
    }

    private func audioFrame(_ id: UUID, _ audio: Audio, finalFlag: UInt32) {
        guard let c = child, c.id == id, c.forced == nil else { return }
        guard let generation = c.generation, audio.generation == generation,
              audio.epoch == c.epoch, finalFlag <= 1 else { force(c, "invalid_audio_identity"); return }
        if c.phase != .pausing && c.phase != .suspended {
            receive(.audio(audio))
        }
    }

    private func controlFrame(_ id: UUID, _ payload: Data) {
        guard let c = child, c.id == id, c.forced == nil else { return }
        guard let event = (try? JSONSerialization.jsonObject(with: payload)) as? [String: Any],
              event["v"] as? Int == 1, let kind = event["event"] as? String
        else { force(c, "invalid_control_frame"); return }
        if let generation = c.generation, let observed = event["generation"] as? UInt64, generation != observed {
            force(c, "wrong_session_generation"); return
        }
        switch kind {
        case "hello" where c.phase == .starting: c.phase = .idle; cancelDeadline(c)
        case "bundle_loading" where c.phase == .loading: break
        case "bundle_ready" where c.phase == .loading: c.phase = .idle; c.loaded = true; cancelDeadline(c)
        case "bundle_unloaded" where c.phase == .unloading: c.phase = .idle; c.loaded = false; cancelDeadline(c)
        case "session_ready" where c.phase == .creating:
            guard let generation = event["generation"] as? UInt64, let epoch = event["epoch"] as? UInt64
            else { force(c, "invalid_session_ready"); return }
            c.phase = .active; c.generation = generation; c.epoch = epoch
        case "input_credit":
            guard c.phase == .active else { return }
            guard let seq = event["next_unit_seq"] as? UInt64, let epoch = event["epoch"] as? UInt64,
                  epoch == c.epoch, c.credit == nil else { force(c, "invalid_credit"); return }
            c.credit = Credit(sequence: seq, epoch: epoch)
            if event["prefetch"] as? Bool == false { cancelDeadline(c) }
        case "input_idle":
            if c.phase == .active, let credit = c.credit, event["next_unit_seq"] as? UInt64 == credit.sequence,
               event["epoch"] as? UInt64 == credit.epoch { cancelDeadline(c) }
        case "stage", "decision":
            if c.phase == .active {
                arm(c, "operation_timeout")
            }
        case "suspending", "interrupted":
            guard let epoch = event["epoch"] as? UInt64, epoch > c.epoch else { force(c, "invalid_epoch"); return }
            c.epoch = epoch; c.credit = nil
        case "suspended":
            guard [.active, .pausing, .closing].contains(c.phase), let generation = c.generation,
                  event["generation"] as? UInt64 == generation, let epoch = event["epoch"] as? UInt64, epoch > c.epoch
            else { force(c, "invalid_suspended_state"); return }
            c.epoch = epoch; c.credit = nil
            if c.phase != .closing { c.phase = .suspended; cancelDeadline(c) }
        case "resumed" where c.phase == .resuming:
            guard event["epoch"] as? UInt64 == c.epoch else { force(c, "invalid_resumed_epoch"); return }
            c.phase = .active
        case "closed" where c.phase == .closing: c.phase = .idle; c.generation = nil; c.credit = nil; cancelDeadline(c)
        case "faulted":
            if event["life"] as? String == "quarantined" { force(c, "quarantined") }
            else { c.phase = .idle; c.generation = nil; c.credit = nil; cancelDeadline(c) }
        case "rejected":
            if event["op"] as? String != "set_voice", [.loading, .unloading, .creating].contains(c.phase) {
                c.phase = .idle; cancelDeadline(c)
            }
            if c.phase == .resuming && event["op"] as? String == "resume" { c.phase = .suspended; cancelDeadline(c) }
        case "runtime_params", "force_listen", "unit_metrics", "status", "playback_acked", "vision_state", "voice_state": break
        case "bye" where c.phase == .stopping: c.bye = true
        default: force(c, "unexpected_helper_event"); return
        }
        receive(.control(event))
    }

    private func endOfPipe(_ id: UUID, malformed: Bool) {
        guard let c = child, c.id == id else { return }
        c.eof = true
        if malformed {
            if c.exit != nil { c.forced = c.forced ?? "truncated_frame" }
            else { force(c, "truncated_frame") }
        }
        if c.exit == nil && c.forced == nil { arm(c, "pipe_timeout", seconds: 1) }
        settle(c)
    }

    private func exited(_ id: UUID, _ status: Int32) {
        guard let c = child, c.id == id else { return }
        c.exit = status
        if !c.eof { arm(c, "pipe_timeout", seconds: 1) }
        settle(c)
    }

    private func settle(_ c: Child) {
        guard let status = c.exit, c.eof else { return }
        cancelDeadline(c)
        let handle = c.input.fileHandleForWriting
        c.writer.async { try? handle.close() }
        child = nil
        receive(.reaped(status: status, clean: status == 0 && c.bye && c.forced == nil, reason: c.forced))
    }

    private enum RawFrame: Sendable {
        case rawControl(Data)
        case audio(Audio, finalFlag: UInt32)
        case malformedAudio
        case malformedControl
    }

    private nonisolated static func readFrame(_ fd: Int32) throws -> RawFrame? {
        var sizeLE: UInt32 = 0
        let hasHeader = try withUnsafeMutableBytes(of: &sizeLE) { buffer in
            try readExact(fd, into: buffer, allowEOF: true)
        }
        guard hasHeader else { return nil }
        let size = Int(UInt32(littleEndian: sizeLE))
        guard size > 0 && size <= 1024 * 1024 else { throw Failure.invalidFrame }

        var kind: UInt8 = 0
        try withUnsafeMutableBytes(of: &kind) { buffer in
            _ = try readExact(fd, into: buffer, allowEOF: false)
        }
        if kind == 3 {
            let pcmSize = size - 29
            guard size >= 31 && pcmSize % 2 == 0 else {
                try drainExact(fd, count: size - 1)
                return .malformedAudio
            }
            let meta = try withUnsafeTemporaryAllocation(byteCount: 28, alignment: 8) { buffer in
                _ = try readExact(fd, into: buffer, allowEOF: false)
                return (
                    UInt64(littleEndian: buffer.loadUnaligned(fromByteOffset: 0, as: UInt64.self)),
                    UInt64(littleEndian: buffer.loadUnaligned(fromByteOffset: 8, as: UInt64.self)),
                    UInt64(littleEndian: buffer.loadUnaligned(fromByteOffset: 16, as: UInt64.self)),
                    UInt32(littleEndian: buffer.loadUnaligned(fromByteOffset: 24, as: UInt32.self))
                )
            }
            var pcm = Data(count: pcmSize)
            try pcm.withUnsafeMutableBytes { buffer in
                _ = try readExact(fd, into: buffer, allowEOF: false)
            }
            return .audio(
                Audio(generation: meta.0, unitSeq: meta.1, epoch: meta.2, final: meta.3 == 1, pcm16le: pcm),
                finalFlag: meta.3
            )
        }
        guard kind == 1, size <= 65537 else {
            try drainExact(fd, count: size - 1)
            return .malformedControl
        }
        var payload = Data(count: size - 1)
        if size > 1 {
            try payload.withUnsafeMutableBytes { buffer in
                _ = try readExact(fd, into: buffer, allowEOF: false)
            }
        }
        return .rawControl(payload)
    }

    private nonisolated static func drainExact(_ fd: Int32, count: Int) throws {
        guard count > 0 else { return }
        try withUnsafeTemporaryAllocation(byteCount: min(count, 8192), alignment: 1) { scratch in
            var remaining = count
            while remaining > 0 {
                let chunk = min(remaining, scratch.count)
                _ = try readExact(fd, into: UnsafeMutableRawBufferPointer(start: scratch.baseAddress!, count: chunk), allowEOF: false)
                remaining -= chunk
            }
        }
    }

    private nonisolated static func readExact(_ fd: Int32, into buffer: UnsafeMutableRawBufferPointer, allowEOF: Bool) throws -> Bool {
        var offset = 0
        while offset < buffer.count {
            let n = Darwin.read(fd, buffer.baseAddress!.advanced(by: offset), buffer.count - offset)
            if n < 0 && errno == EINTR { continue }
            if n == 0 && offset == 0 && allowEOF { return false }
            if n <= 0 { throw Failure.invalidFrame }
            offset += n
        }
        return true
    }

    private static func append<T: FixedWidthInteger>(_ value: T, to data: inout Data) {
        withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) }
    }
}
