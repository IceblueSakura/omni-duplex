import Darwin
import Foundation

/// One UI-facing owner for one child at a time. Never calls waitUntilExit on
/// the UI thread, never treats a signal or a clean pipe EOF as Runtime.Closed.
@MainActor public final class SessionSupervisor {
    public enum Command: String {
        case next, interrupt, suspend, resume, finish, abort
        case forceListenOn = "force_listen_on", forceListenOff = "force_listen_off"
        case updateRuntimeParams = "update_runtime_params"
    }
    public enum Failure: Error {
        case busy, staleSession, finishing, notAwaitingInput, notSuspended, commandPipe(Int32), invalidTimeout, invalidRuntimeParams
    }
    public typealias Event = [String: Any]
    private final class Child {
        let id = UUID().uuidString
        let process = Process(), input = Pipe(), output = Pipe()
        var deadline: Task<Void, Never>?
        var exitStatus: Int32?, terminal: String?, reason: String?
        var eof = false, finishing = false, outcomeSent = false
        var forced: String?
        var awaitingInput = false
        var suspended = false
        let operationTimeout: Double, finishTimeout: Double
        init(operation: Double, finish: Double) { operationTimeout = operation; finishTimeout = finish }
    }
    private var child: Child?
    public var activeID: String? { child?.id }
    private let receive: (Event) -> Void
    public init(receive: @escaping (Event) -> Void) { self.receive = receive }

    deinit {
        // Releasing the owner is abandonment, not permission to let a stuck
        // worker outlive the session. No blocking joins on UI teardown.
        if let c = child, c.process.isRunning { _ = Darwin.kill(c.process.processIdentifier, SIGKILL) }
    }

    /// `arguments` are worker options (excluding --session). A fresh output
    /// directory is required by the worker. Debug output is never parsed.
    @discardableResult public func start(executable: URL, arguments: [String], log: FileHandle,
                                         startupTimeout: Double = 60, operationTimeout: Double = 30,
                                         finishTimeout: Double = 15) throws -> String {
        guard child == nil else { throw Failure.busy }
        guard [startupTimeout, operationTimeout, finishTimeout].allSatisfy({ $0.isFinite && $0 > 0 && $0 <= 3600 })
        else { throw Failure.invalidTimeout }
        let c = Child(operation: operationTimeout, finish: finishTimeout), p = c.process, id = c.id
        let fd = c.input.fileHandleForWriting.fileDescriptor
        guard fcntl(fd, F_SETNOSIGPIPE, 1) == 0, fcntl(fd, F_SETFL, O_NONBLOCK) == 0
        else { throw Failure.commandPipe(errno) }
        p.executableURL = executable; p.arguments = ["--session", id] + arguments
        p.standardInput = c.input; p.standardOutput = c.output; p.standardError = log
        p.terminationHandler = { [weak self] p in
            let status = p.terminationStatus
            Task { @MainActor in self?.exited(id, status) }
        }
        try p.run()
        child = c
        arm(c, startupTimeout, "startup_timeout")
        let reader = c.output.fileHandleForReading
        // Frame on bytes, not on reads or Unicode scalars. Await each delivery
        // for order and backpressure; no unbounded async stream or log queue.
        Task.detached { [weak self] in
            var partial = Data()
            var readOffset = 0
            var buffer = [UInt8](repeating: 0, count: 8192)
            do {
                while true {
                    let n = buffer.withUnsafeMutableBytes { Darwin.read(reader.fileDescriptor, $0.baseAddress, $0.count) }
                    if n == 0 { break }
                    if n < 0 && errno == EINTR { continue }
                    guard n > 0 else { throw POSIXError(POSIXErrorCode(rawValue: errno) ?? .EIO) }
                    partial.append(contentsOf: buffer[..<n])
                    while let lf = partial[readOffset...].firstIndex(of: 10) {
                        let lineLen = lf - readOffset
                        guard lineLen <= 65536 else { throw CocoaError(.fileReadTooLarge) }
                        let line = Data(partial[readOffset..<lf])
                        readOffset = lf + 1
                        await self?.line(id, line)
                    }
                    if readOffset == partial.count {
                        partial.removeAll(keepingCapacity: true)
                        readOffset = 0
                    } else if readOffset >= 16384 {
                        partial.removeFirst(readOffset)
                        readOffset = 0
                    }
                    guard partial.count - readOffset <= 65536 else { throw CocoaError(.fileReadTooLarge) }
                }
                let remaining = partial.count - readOffset
                await self?.endOfPipe(id, remaining == 0 ? nil : "truncated event")
            } catch { await self?.endOfPipe(id, error.localizedDescription) }
        }
        receive(["event": "started", "session": id, "pid": p.processIdentifier])
        return id
    }

    public func send(_ command: Command, session id: String, listenProbabilityScale: Double? = nil) throws {
        guard let c = child, c.id == id, !c.outcomeSent else { throw Failure.staleSession }
        if command == .abort { force(c, "aborted"); return }
        guard !c.finishing && c.forced == nil && c.exitStatus == nil && c.terminal == nil else { throw Failure.finishing }
        var fields = ""
        if command == .updateRuntimeParams {
            guard let scale = listenProbabilityScale, scale.isFinite else { throw Failure.invalidRuntimeParams }
            fields = ",\"listen_prob_scale\":\(scale)"
        } else if listenProbabilityScale != nil { throw Failure.invalidRuntimeParams }
        if command == .finish { c.finishing = true; arm(c, c.finishTimeout, "finish_timeout") }
        if command == .resume {
            guard c.suspended else { throw Failure.notSuspended }
            arm(c, c.operationTimeout, "worker_timeout")
        }
        if command == .next {
            guard c.awaitingInput else { throw Failure.notAwaitingInput }
            c.awaitingInput = false; arm(c, c.operationTimeout, "worker_timeout")
        }
        let bytes = Data("{\"session\":\"\(id)\",\"op\":\"\(command.rawValue)\"\(fields)}\n".utf8)
        var n: Int
        repeat {
            n = bytes.withUnsafeBytes { Darwin.write(c.input.fileHandleForWriting.fileDescriptor, $0.baseAddress, $0.count) }
        } while n < 0 && errno == EINTR
        guard n == bytes.count else {
            let error = errno
            force(c, "command_pipe_failure"); throw Failure.commandPipe(error)
        }
    }

    private func arm(_ c: Child, _ seconds: Double, _ reason: String) {
        c.deadline?.cancel()
        c.deadline = Task { [weak self, weak c] in
            do { try await Task.sleep(nanoseconds: UInt64(seconds * 1e9)) } catch { return }
            guard let self, let c, self.child === c else { return }
            if reason == "reap_timeout" {
                // Bound the caller's wait even if the OS cannot reap yet. Keep
                // ownership and refuse restart until termination is confirmed.
                self.outcome(c, "unresponsive", c.forced)
            } else if reason == "pipe_timeout" {
                c.eof = true; c.reason = "worker event pipe did not close"; self.settle(c)
            } else { self.force(c, reason) }
        }
    }

    private func force(_ c: Child, _ reason: String) {
        guard c.forced == nil, c.exitStatus == nil, c.process.isRunning else { return }
        c.forced = reason
        _ = Darwin.kill(c.process.processIdentifier, SIGKILL)
        arm(c, 1, "reap_timeout")
    }

    private func line(_ id: String, _ bytes: Data) {
        guard let c = child, c.id == id, !c.outcomeSent, c.forced == nil else { return }
        guard let e = (try? JSONSerialization.jsonObject(with: bytes)) as? Event,
              e["v"] as? Int == 1, e["session"] as? String == id, let kind = e["event"] as? String,
              c.terminal == nil else { c.reason = "invalid worker event"; force(c, "protocol_error"); return }
        switch kind {
        case "closed", "error":
            c.terminal = kind; c.reason = e["reason"] as? String
        case "awaiting_input": c.awaitingInput = true
        case "suspending": c.awaitingInput = false
        case "suspended": c.awaitingInput = false; c.suspended = true
        case "resumed": c.suspended = false
        case "stage", "ready": c.awaitingInput = false
        case "interrupted", "rejected", "finishing", "decision", "audio", "tail", "render_pending", "input_idle",
             "force_listen", "runtime_params": break
        default: c.reason = "unknown worker event"; force(c, "protocol_error"); return
        }
        if !c.finishing && c.exitStatus == nil {
            if kind == "suspended" || (kind == "awaiting_input" && e["prefetch"] as? Bool != true)
                || (kind == "input_idle" && c.awaitingInput) {
                c.deadline?.cancel()
            }
            else if c.terminal != nil || ["ready", "stage", "render_pending", "audio", "decision", "suspending", "resumed"].contains(kind) {
                arm(c, c.operationTimeout, "worker_timeout")
            }
        }
        receive(e)
    }

    private func endOfPipe(_ id: String, _ error: String?) {
        guard let c = child, c.id == id else { return }
        c.eof = true
        if let error { c.reason = error; force(c, "protocol_error") }
        else if c.exitStatus == nil && c.forced == nil && !c.finishing { arm(c, c.operationTimeout, "worker_timeout") }
        settle(c)
    }
    private func exited(_ id: String, _ status: Int32) {
        guard let c = child, c.id == id else { return }
        c.exitStatus = status
        if !c.eof { arm(c, 1, "pipe_timeout") }
        settle(c)
    }
    private func settle(_ c: Child) {
        guard c.eof, let status = c.exitStatus else { return }
        c.deadline?.cancel(); try? c.input.fileHandleForWriting.close()
        child = nil
        if c.outcomeSent { receive(["event":"reaped", "session":c.id, "status": status]); return }
        let clean = status == 0 && c.terminal == "closed" && c.reason == nil
        outcome(c, c.forced != nil ? "forced" : clean ? "closed" : "failed", c.forced ?? c.reason)
    }
    private func outcome(_ c: Child, _ result: String, _ reason: String?) {
        guard !c.outcomeSent else { return }; c.outcomeSent = true
        var e: Event = ["event": "outcome", "session": c.id, "result": result]
        if let reason { e["reason"] = reason }; if let status = c.exitStatus { e["status"] = status }
        receive(e)
    }
}
