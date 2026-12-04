import AppKit
import Darwin
import OmniSessionHost

@MainActor final class SandboxCheckApp: NSObject, NSApplicationDelegate {
    static func run() -> Never {
        setvbuf(stdout, nil, _IONBF, 0)
        let app = NSApplication.shared
        let delegate = SandboxCheckApp()
        app.delegate = delegate
        app.setActivationPolicy(.regular)
        withExtendedLifetime(delegate) { app.run() }
        exit(1)
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        NSApp.activate()
        Task {
            do { try await HelperCheck.sandboxCheck(); exit(0) }
            catch { print("omni-helper-check: \(error)"); exit(1) }
        }
    }
}

extension HelperCheck {
    @MainActor static func sandboxCheck() async throws {
        let bundle = Bundle.main
        let executable = bundle.bundleURL.appendingPathComponent("Contents/Helpers/omni-duplex-helper")
        guard let voice = bundle.url(forResource: "default_ref_audio", withExtension: "wav") else {
            throw Failure(message: "missing bundled reference audio")
        }
        let (stream, continuation) = AsyncStream<ResidentHelperHost.Event>.makeStream()
        var cursor = stream.makeAsyncIterator()
        let host = ResidentHelperHost { continuation.yield($0) }
        try host.launch(executable: executable, log: .standardError, operationTimeout: 60)
        _ = try await control("hello", &cursor)
        print("PASS embedded Helper started under the signed App")

        let filename = "MiniCPM-o-4_5-Q4_K_M.gguf"
        // GGUF's open failure (EPERM) is in Helper stderr; the C API reports initialization failure.
        func expectDenied(_ fields: [String: String], reason: String = "initialization failed") async throws {
            try host.send("load_bundle", fields: fields)
            let reply = try await control("rejected", &cursor)
            guard reply["op"] as? String == "load_bundle", (reply["reason"] as? String)?.contains(reason) == true else {
                throw Failure(message: "unexpected load rejection: \(reply)")
            }
        }

        let panel = NSOpenPanel()
        panel.title = "Omni Duplex Sandbox Check"
        panel.message = "Choose the MiniCPM-o 4.5 model directory to test the Helper’s temporary read grant."
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.prompt = "Select Model Directory"
        if CommandLine.arguments.count == 2 {
            let hint = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
            try await expectDenied(["model_path": hint.appendingPathComponent(filename).path,
                                    "reference_audio_path": voice.path])
            print("PASS model path alone rejected by Helper before selection")
            panel.directoryURL = hint
        }
        let selection = await withCheckedContinuation { continuation in
            panel.begin { continuation.resume(returning: $0) }
        }
        guard selection == .OK, let directory = panel.url else {
            throw Failure(message: "no directory selected via NSOpenPanel")
        }
        let model = directory.appendingPathComponent(filename)
        let bookmark = try { () -> ResidentHelperHost.ModelDirectoryBookmark in
            defer { directory.stopAccessingSecurityScopedResource() }
            let readFD = open(model.path, O_RDONLY | O_CLOEXEC)
            guard readFD >= 0 else { throw Failure(message: "App cannot read selected model: errno \(errno)") }
            close(readFD)
            // Do not create or truncate a file. A write-open alone must be denied.
            let writeFD = open(model.path, O_WRONLY | O_CLOEXEC)
            let writeError = errno
            if writeFD >= 0 { close(writeFD) }
            guard writeFD < 0, writeError == EPERM || writeError == EACCES else {
                throw Failure(message: "App's selected model access was not read-only: fd=\(writeFD), errno=\(writeError)")
            }
            print("PASS selected model readable but not writable by App")
            return try ResidentHelperHost.ModelDirectoryBookmark(selectedDirectory: directory)
        }()

        let raw = ["model_path": model.path, "reference_audio_path": voice.path]
        try await expectDenied(raw)
        print("PASS model path alone rejected by Helper after App released its grant")
        try await expectDenied(["model_directory_bookmark": "!", "model_filename": filename,
                                "reference_audio_path": voice.path], reason: "invalid model directory bookmark encoding")
        print("PASS malformed bookmark rejected by Helper")

        try host.loadBundle(modelDirectory: bookmark, modelFilename: "missing.gguf", referenceAudio: voice)
        let missing = try await control("rejected", &cursor)
        guard (missing["reason"] as? String)?.contains("required file not found:") == true else {
            throw Failure(message: "bookmarked load did not reach file validation: \(missing)")
        }
        try await expectDenied(raw)
        print("PASS Helper releases model access after failed load")

        try host.loadBundle(modelDirectory: bookmark, modelFilename: filename, referenceAudio: voice)
        let ready = try await control("bundle_ready", &cursor)
        try host.send("create_session", fields: ["session_id": "sandbox-check"])
        _ = try await control("session_ready", &cursor)
        _ = try await control("input_credit", &cursor)
        try host.send("finish")
        _ = try await control("closed", &cursor)
        print("PASS Helper loaded a real bundle and opened a session; footprint_bytes=\(ready["footprint_bytes"] ?? "unavailable")")

        try host.send("unload_bundle")
        _ = try await control("bundle_unloaded", &cursor)
        try await expectDenied(raw)
        print("PASS Helper releases model access after unload")
        try host.send("shutdown")
        _ = try await reaped(&cursor, clean: true)
        print("PASS signed sandbox bookmark check")
    }
}
