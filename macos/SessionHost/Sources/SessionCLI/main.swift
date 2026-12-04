import Darwin
import CoreFoundation
import Foundation
import OmniSessionHost

// A small, persistent, headless client of the same API an App can import.
@main enum CLI {
    @MainActor static func main() async {
        let args = CommandLine.arguments
        guard args.count == 2, args[1] != "--help" else {
            print("""
            Usage: omni-session-host /absolute/path/to/omni_audio_run
            JSON lines on stdin/stdout. Worker diagnostics go to stderr. Examples:
              {"op":"start","args":["--model","m.gguf","--reference","ref.wav","--input","a.wav","--output","new-dir"]}
              {"op":"next","session":"ID from started"}
              {"op":"finish","session":"ID from started"}
            Also accepts interrupt, suspend, resume, and abort. Suspend/resume require file inputs.
            force_listen_on interrupts once and locks Listen; force_listen_off releases it.
            update_runtime_params accepts a numeric listen_prob_scale.
            Wait for suspended before resume and outcome before starting again.
            Optional start fields: startupTimeout, operationTimeout, finishTimeout (seconds).
            EOF abandons the active session. Normal batch clients keep stdin open until outcome.
            """); if args.count != 2 { exit(2) }; return
        }
        let executable = URL(fileURLWithPath: args[1])
        func emit(_ event: [String: Any]) {
            guard var bytes = try? JSONSerialization.data(withJSONObject: event) else { exit(2) }
            bytes.append(10); FileHandle.standardOutput.write(bytes)
        }
        let host = SessionSupervisor(receive: emit)
        // Read stdin off the main actor: watchdogs and child callbacks stay
        // live while a human/client is idle. Process one command at a time.
        while let line = await Task.detached(operation: { readLine() }).value {
            do {
                guard let obj = try JSONSerialization.jsonObject(with: Data(line.utf8)) as? [String: Any],
                      let op = obj["op"] as? String else { throw CocoaError(.fileReadCorruptFile) }
                if op == "start" {
                    guard let arguments = obj["args"] as? [String] else { throw CocoaError(.fileReadCorruptFile) }
                    try host.start(executable: executable, arguments: arguments, log: .standardError,
                                   startupTimeout: obj["startupTimeout"] as? Double ?? 60,
                                   operationTimeout: obj["operationTimeout"] as? Double ?? 30,
                                   finishTimeout: obj["finishTimeout"] as? Double ?? 15)
                } else {
                    guard let id = obj["session"] as? String,
                          let command = SessionSupervisor.Command(rawValue: op) else { throw SessionSupervisor.Failure.staleSession }
                    let scale: Double?
                    if let raw = obj["listen_prob_scale"] {
                        guard let number = raw as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID()
                        else { throw SessionSupervisor.Failure.invalidRuntimeParams }
                        scale = number.doubleValue
                    } else { scale = nil }
                    try host.send(command, session: id, listenProbabilityScale: scale)
                }
            } catch { emit(["event":"host_error", "reason":String(describing: error)]) }
        }
        if let id = host.activeID {
            try? host.send(.abort, session: id)
            let deadline = ContinuousClock.now + .seconds(2)
            while host.activeID != nil && ContinuousClock.now < deadline { try? await Task.sleep(nanoseconds: 10_000_000) }
        }
    }
}
