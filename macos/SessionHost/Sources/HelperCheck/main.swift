import Darwin
import Foundation
import OmniSessionHost

@main enum HelperCheck {
    struct Failure: Error { let message: String }
    typealias Cursor = AsyncStream<ResidentHelperHost.Event>.Iterator

    @MainActor static func main() {
        if Bundle.main.bundleIdentifier == "local.omniduplex.sandbox-check" { SandboxCheckApp.run() }
        Task {
            do { try await run(CommandLine.arguments); exit(0) }
            catch {
                FileHandle.standardError.write(Data("omni-helper-check: \(error)\n".utf8))
                exit(1)
            }
        }
        dispatchMain()
    }

    @MainActor static func control(_ expected: String, _ stream: inout Cursor) async throws -> [String: Any] {
        while let event = await stream.next() {
            switch event {
            case .control(let fields):
                let kind = fields["event"] as? String
                if kind == expected { return fields }
                if ["bundle_ready", "closed", "rejected", "faulted", "bye"].contains(kind ?? "") {
                    throw Failure(message: "waiting for \(expected): \(fields)")
                }
            case .audio: break
            case .reaped, .unresponsive: throw Failure(message: "Helper lost waiting for \(expected): \(event)")
            }
        }
        throw Failure(message: "end of stream")
    }

    @MainActor static func reaped(_ stream: inout Cursor, clean: Bool) async throws -> String? {
        while let event = await stream.next() {
            switch event {
            case .reaped(let status, let observedClean, let reason):
                guard clean == observedClean, clean ? status == 0 : status == SIGKILL else {
                    throw Failure(message: "unexpected exit result: \(event)")
                }
                return reason
            case .unresponsive: throw Failure(message: "unresponsive Helper was not reaped")
            default: break
            }
        }
        throw Failure(message: "missing reap confirmation")
    }

    @MainActor private static func run(_ args: [String]) async throws {
        guard args.count >= 6 else {
            throw Failure(message: "usage: omni-helper-check HELPER LLM VOICE PCM16_UNIT PCM16_UNIT ...")
        }
        let exe = URL(fileURLWithPath: args[1]), log = FileHandle.standardError
        let load = ["model_path": args[2], "reference_audio_path": args[3]]
        let inputs = try args.dropFirst(4).map { try Data(contentsOf: URL(fileURLWithPath: $0)) }
        var frames = 0, decisions: [String] = []
        var delivered: [ResidentHelperHost.Audio] = []
        let (stream, continuation) = AsyncStream<ResidentHelperHost.Event>.makeStream()
        var cursor = stream.makeAsyncIterator()
        let host = ResidentHelperHost { event in
            if case .audio(let item) = event { frames += item.pcm16le.count / 2; delivered.append(item) }
            if case .control(let item) = event, item["event"] as? String == "decision" {
                decisions.append("\(item["decision"] as? String ?? "?"):\(item["text"] as? String ?? "")")
            }
            continuation.yield(event)
        }
        try host.launch(executable: exe, log: log)
        _ = try await control("hello", &cursor)
        try host.send("load_bundle", fields: load)
        _ = try await control("bundle_ready", &cursor)
        var first: (Int, [String])?
        var prefetched = false
        var acked = 0
        for round in 1...2 {
            frames = 0; decisions = []; delivered = []
            try host.send("create_session", fields: ["session_id": "swift-\(round)", "startup_listen": 1])
            let ready = try await control("session_ready", &cursor)
            guard case .sessionReady(_, _, _, let kv?, _) = ResidentHelperHost.ControlEvent.parse(ready),
                  kv.revision == 0, kv.rolledBackUnits == 0, kv.rolledBackTokens == 0
            else { throw Failure(message: "missing initial KV revision/rollback fields") }
            _ = try await control("input_credit", &cursor)
            if round == 1 {
                try host.send("suspend")
                _ = try await control("suspended", &cursor)
                do { try host.pushPCM(inputs[0]); throw Failure(message: "suspended push was accepted") }
                catch ResidentHelperHost.Failure.missingCredit {}
                try host.send("resume")
                _ = try await control("resumed", &cursor)
                _ = try await control("input_credit", &cursor)
                try host.send("force_listen_on")
                _ = try await control("interrupted", &cursor)
                let listening = try await control("force_listen", &cursor)
                guard listening["enabled"] as? Bool == true else { throw Failure(message: "Listen did not latch") }
                _ = try await control("input_credit", &cursor)
                try host.send("force_listen_off")
                let released = try await control("force_listen", &cursor)
                guard released["enabled"] as? Bool == false else { throw Failure(message: "Listen did not release") }
            }
            for input in inputs {
                try host.pushPCM(input)
                let credit = try await control("input_credit", &cursor)
                if credit["prefetch"] as? Bool == true {
                    let idle = try await control("input_idle", &cursor)
                    guard idle["next_unit_seq"] as? Int == credit["next_unit_seq"] as? Int else {
                        throw Failure(message: "idle did not settle the prefetched credit")
                    }
                    prefetched = true
                }
                let pendingAcks = delivered
                delivered.removeAll(keepingCapacity: true)
                for pcm in pendingAcks {
                    let played = UInt64(pcm.pcm16le.count / 2)
                    try host.ackPlayback(unitSeq: pcm.unitSeq, epoch: pcm.epoch, playedFrames: played)
                    let ack = try await control("playback_acked", &cursor)
                    guard ResidentHelperHost.ControlEvent.parse(ack) == .playbackAcked(
                        generation: pcm.generation, unitSeq: pcm.unitSeq, epoch: pcm.epoch, playedFrames: played
                    ) else { throw Failure(message: "incorrect playback acknowledgement") }
                    acked += 1
                }
            }
            try host.send("finish")
            let closed = try await control("closed", &cursor)
            guard closed["committed"] as? Int == inputs.count && frames > 0 && decisions.count == inputs.count
            else { throw Failure(message: "incomplete real session") }
            if let first, first.0 != frames || first.1 != decisions { throw Failure(message: "reuse changed output") }
            first = (frames, decisions)
        }
        try host.send("shutdown")
        _ = try await reaped(&cursor, clean: true)
        guard prefetched, acked > 0 else { throw Failure(message: "no prefetch idle or ack checkpoint observed") }
        print("PASS Swift resident host: two sessions with pause/resume, prefetch idle, \(acked) playback acks and matching \(frames) PCM frames")

        try host.launch(executable: exe, log: log, operationTimeout: 0.5)
        _ = try await control("hello", &cursor)
        guard let pid = host.processID, Darwin.kill(pid, SIGSTOP) == 0 else { throw Failure(message: "cannot stall test Helper") }
        try host.send("load_bundle", fields: load)
        do { try host.launch(executable: exe, log: log); throw Failure(message: "restart allowed before reap") }
        catch ResidentHelperHost.Failure.busy {}
        let reason = try await reaped(&cursor, clean: false)
        guard reason == "command_timeout" else { throw Failure(message: "incorrect watchdog outcome") }
        try host.launch(executable: exe, log: log)
        _ = try await control("hello", &cursor)
        try host.send("shutdown")
        _ = try await reaped(&cursor, clean: true)
        print("PASS watchdog: stalled Helper killed and reaped before restart")
    }
}
