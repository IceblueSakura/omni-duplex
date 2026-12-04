import Darwin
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
            Also accepts interrupt and abort. Wait for outcome before starting again.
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
                    try host.send(command, session: id)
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
