import Darwin
import Foundation

/// Owner of one resident, framed Helper. This does not own the audio device or
/// decide App policy (routing, recording, pressure signal delivery, retry UX).
@MainActor public final class ResidentHelperHost {
    public struct Audio {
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
    public enum Failure: Error { case busy, invalidState, invalidFrame, missingCredit, backpressure, pipe(Int32) }

    private enum Phase { case starting, idle, loading, unloading, creating, active, pausing, suspended, resuming, closing, stopping }
    private struct Credit { let sequence, epoch: UInt64 }
    private final class Child {
        let id = UUID(), process = Process(), input = Pipe(), output = Pipe()
        let writer = DispatchQueue(label: "omni.resident-helper.stdin")
        let timeout: Double
        var phase = Phase.starting, loaded = false, eof = false, bye = false
        var generation: UInt64?, epoch: UInt64 = 0, credit: Credit?
        var writes = 0, deadline: Task<Void, Never>?, forced: String?, exit: Int32?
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
            do {
                while let header = try Self.read(reader.fileDescriptor, count: 4, allowEOF: true) {
                    let size = Int(header.withUnsafeBytes { UInt32(littleEndian: $0.loadUnaligned(as: UInt32.self)) })
                    guard size > 0 && size <= 1024 * 1024,
                          let frame = try Self.read(reader.fileDescriptor, count: size, allowEOF: false)
                    else { throw Failure.invalidFrame }
                    await self?.frame(id, frame)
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

    /// The caller owns the App's grant; the Helper owns its copy until bundle unload.
    public func loadBundle(modelDirectory: ModelDirectoryBookmark, modelFilename: String, referenceAudio: URL) throws {
        guard referenceAudio.isFileURL else { throw Failure.invalidState }
        try send("load_bundle", fields: ["model_directory_bookmark": modelDirectory.data.base64EncodedString(),
                                        "model_filename": modelFilename,
                                        "reference_audio_path": referenceAudio.path])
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
        enqueue(c, type: 1, payload: payload)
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
        var data = Data()
        Self.append(generation, to: &data)
        Self.append(credit.sequence, to: &data)
        Self.append(credit.epoch, to: &data)
        Self.append(UInt32(forceListen ? 1 : 0), to: &data)
        data.append(pcm16le)
        if let imageBytes { data.append(imageBytes) }
        enqueue(c, type: 2, payload: data)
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
        var data = Data(capacity: 44 + pcmSize + imageSize + textSize)
        Self.append(generation, to: &data)
        Self.append(credit.sequence, to: &data)
        Self.append(credit.epoch, to: &data)
        Self.append(UInt32(forceListen ? 1 : 0), to: &data)
        Self.append(UInt32(maxSliceNums), to: &data)
        Self.append(UInt32(pcmSize / 2), to: &data)
        Self.append(UInt32(imageSize), to: &data)
        Self.append(UInt32(textSize), to: &data)
        if let pcm16le { data.append(pcm16le) }
        if let imageBytes { data.append(imageBytes) }
        data.append(contentsOf: text)
        enqueue(c, type: 4, payload: data)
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

    private func enqueue(_ c: Child, type: UInt8, payload: Data) {
        var frame = Data()
        Self.append(UInt32(1 + payload.count), to: &frame)
        frame.append(type)
        frame.append(payload)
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

    private func arm(_ c: Child, _ reason: String, seconds: Double? = nil) {
        c.deadline?.cancel()
        c.deadline = Task { [weak self, weak c] in
            guard let timeout = seconds ?? c?.timeout else { return }
            do { try await Task.sleep(nanoseconds: UInt64(timeout * 1e9)) } catch { return }
            guard let self, let c, self.child === c else { return }
            if reason == "reap_timeout" {
                self.receive(.unresponsive(reason: c.forced ?? reason)) // still owns the child
            } else if reason == "pipe_timeout", c.exit != nil {
                c.forced = c.forced ?? reason
                c.eof = true
                self.settle(c)
            } else { self.force(c, reason) }
        }
    }

    private func force(_ c: Child, _ reason: String) {
        guard c.forced == nil, c.exit == nil else { return }
        c.forced = reason
        if c.process.isRunning { _ = Darwin.kill(c.process.processIdentifier, SIGKILL) }
        arm(c, "reap_timeout", seconds: 1)
    }

    private func frame(_ id: UUID, _ frame: Data) {
        guard let c = child, c.id == id, c.forced == nil else { return }
        if frame[0] == 3 {
            guard frame.count >= 31 && (frame.count - 29) % 2 == 0,
                  let generation = c.generation else { force(c, "invalid_audio_frame"); return }
            let meta = frame.withUnsafeBytes { bytes in
                (UInt64(littleEndian: bytes.loadUnaligned(fromByteOffset: 1, as: UInt64.self)),
                 UInt64(littleEndian: bytes.loadUnaligned(fromByteOffset: 9, as: UInt64.self)),
                 UInt64(littleEndian: bytes.loadUnaligned(fromByteOffset: 17, as: UInt64.self)),
                 UInt32(littleEndian: bytes.loadUnaligned(fromByteOffset: 25, as: UInt32.self)))
            }
            guard meta.0 == generation, meta.2 == c.epoch, meta.3 <= 1 else { force(c, "invalid_audio_identity"); return }
            if c.phase != .pausing && c.phase != .suspended {
                receive(.audio(Audio(generation: meta.0, unitSeq: meta.1, epoch: meta.2, final: meta.3 == 1,
                                     pcm16le: Data(frame.dropFirst(29)))))
            }
            return
        }
        guard frame[0] == 1, frame.count <= 65537,
              let event = (try? JSONSerialization.jsonObject(with: frame.dropFirst())) as? [String: Any],
              event["v"] as? Int == 1, let kind = event["event"] as? String
        else { force(c, "invalid_control_frame"); return }
        if let generation = c.generation, let observed = event["generation"] as? UInt64, generation != observed {
            force(c, "wrong_session_generation"); return
        }
        switch kind {
        case "hello" where c.phase == .starting: c.phase = .idle; c.deadline?.cancel()
        case "bundle_loading" where c.phase == .loading: break
        case "bundle_ready" where c.phase == .loading: c.phase = .idle; c.loaded = true; c.deadline?.cancel()
        case "bundle_unloaded" where c.phase == .unloading: c.phase = .idle; c.loaded = false; c.deadline?.cancel()
        case "session_ready" where c.phase == .creating:
            guard let generation = event["generation"] as? UInt64, let epoch = event["epoch"] as? UInt64
            else { force(c, "invalid_session_ready"); return }
            c.phase = .active; c.generation = generation; c.epoch = epoch
        case "input_credit":
            guard c.phase == .active else { return } // a credit sent before an in-transit suspend/finish
            guard let seq = event["next_unit_seq"] as? UInt64, let epoch = event["epoch"] as? UInt64,
                  epoch == c.epoch, c.credit == nil else { force(c, "invalid_credit"); return }
            c.credit = Credit(sequence: seq, epoch: epoch)
            if event["prefetch"] as? Bool == false { c.deadline?.cancel() }
        case "input_idle":
            if c.phase == .active, let credit = c.credit, event["next_unit_seq"] as? UInt64 == credit.sequence,
               event["epoch"] as? UInt64 == credit.epoch { c.deadline?.cancel() }
        case "stage", "decision":
            if c.phase == .active {
                // A prefetched credit is not idle. A serial credit is sent
                // only after all speech for the current input has settled.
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
            // Critical pressure can suspend without a host suspend command.
            // A finish already sent while the Helper was draining still owns the watchdog.
            if c.phase != .closing { c.phase = .suspended; c.deadline?.cancel() }
        case "resumed" where c.phase == .resuming:
            guard event["epoch"] as? UInt64 == c.epoch else { force(c, "invalid_resumed_epoch"); return }
            c.phase = .active
        case "closed" where c.phase == .closing: c.phase = .idle; c.generation = nil; c.credit = nil; c.deadline?.cancel()
        case "faulted":
            if event["life"] as? String == "quarantined" { force(c, "quarantined") }
            else { c.phase = .idle; c.generation = nil; c.credit = nil; c.deadline?.cancel() }
        case "rejected":
            // A bundle control may be queued immediately before create/unload.
            // Its rejection is not a rejection of the subsequent lifecycle command.
            if event["op"] as? String != "set_voice", [.loading, .unloading, .creating].contains(c.phase) {
                c.phase = .idle; c.deadline?.cancel()
            }
            if c.phase == .resuming && event["op"] as? String == "resume" { c.phase = .suspended; c.deadline?.cancel() }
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
        c.deadline?.cancel()
        let handle = c.input.fileHandleForWriting
        c.writer.async { try? handle.close() }
        child = nil
        receive(.reaped(status: status, clean: status == 0 && c.bye && c.forced == nil, reason: c.forced))
    }

    private nonisolated static func read(_ fd: Int32, count: Int, allowEOF: Bool) throws -> Data? {
        var data = Data(count: count), offset = 0
        while offset < count {
            let n = data.withUnsafeMutableBytes { bytes in Darwin.read(fd, bytes.baseAddress!.advanced(by: offset), count - offset) }
            if n < 0 && errno == EINTR { continue }
            if n == 0 && offset == 0 && allowEOF { return nil }
            if n <= 0 { throw Failure.invalidFrame }
            offset += n
        }
        return data
    }

    private static func append<T: FixedWidthInteger>(_ value: T, to data: inout Data) {
        withUnsafeBytes(of: value.littleEndian) { data.append(contentsOf: $0) }
    }
}
