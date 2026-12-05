import Darwin
import Foundation
import XCTest
@testable import OmniSessionHost

@MainActor
final class ResidentHelperHostTests: XCTestCase {
    private var tempDirs: [URL] = []

    override func tearDown() async throws {
        for dir in tempDirs {
            try? FileManager.default.removeItem(at: dir)
        }
        tempDirs.removeAll()
        try await super.tearDown()
    }

    private func makeMockHelper(mode: String) throws -> URL {
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("omni-host-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        tempDirs.append(dir)

        let scriptURL = dir.appendingPathComponent("mock-helper.py")
        let script = """
        #!/usr/bin/env python3
        import json, os, struct, sys, time

        MODE = \(String(reflecting: mode))

        def send_frame(kind, payload):
            hdr = struct.pack('<IB', len(payload) + 1, kind)
            sys.stdout.buffer.write(hdr + payload)
            sys.stdout.buffer.flush()

        def send_ctrl(event, **fields):
            body = {'v': 1, 'event': event}
            body.update(fields)
            send_frame(1, json.dumps(body, separators=(',', ':')).encode('utf-8'))

        def send_audio(gen, seq, epoch, final, samples):
            pcm = struct.pack('<' + f'{len(samples)}h', *samples)
            hdr = struct.pack('<QQQI', gen, seq, epoch, 1 if final else 0)
            send_frame(3, hdr + pcm)

        def read_exact(n):
            buf = bytearray()
            while len(buf) < n:
                chunk = sys.stdin.buffer.read(n - len(buf))
                if not chunk:
                    return None
                buf.extend(chunk)
            return bytes(buf)

        def next_frame():
            hdr = read_exact(4)
            if hdr is None:
                return None
            size = struct.unpack('<I', hdr)[0]
            body = read_exact(size)
            if body is None:
                return None
            return body[0], body[1:]

        def main():
            if len(sys.argv) != 2 or sys.argv[1] != '--stdio':
                sys.exit(2)
            send_ctrl('hello', capture_rate=16000, playback_rate=24000)
            gen = 0
            epoch = 1
            admitted = 0
            sid = ''
            loaded = False
            vision_loaded = False
            tier, stride = 'audio_only', 0
            pressure = 'nominal'
            while True:
                fr = next_frame()
                if fr is None:
                    sys.exit(0)
                kind, body = fr
                if kind == 2:
                    assert MODE != 'unit', 'expected kind=4, got kind=2'
                    g, seq, ep, flags = struct.unpack('<QQQI', body[:28])
                    if MODE == 'vision':
                        assert (g, seq, ep, flags) == (gen, 1, epoch, 1)
                        assert body[28:32028] == bytes([0x2a]) * 32000
                        assert body[32028:] == bytes([0x3b]) * 66000
                    if MODE == 'bad_audio_identity':
                        send_audio(g + 99, seq, ep, True, [100, -100, 200, -200])
                        continue
                    send_ctrl('stage', generation=g, session_id=sid, unit_seq=seq, epoch=ep, stage='encode')
                    send_ctrl('stage', generation=g, session_id=sid, unit_seq=seq, epoch=ep, stage='llm')
                    send_ctrl('decision', generation=g, session_id=sid, unit_seq=seq, epoch=ep, decision='speak', text='ok',
                              metrics={'ms_apm': 12.5, 'ms_llm_prefill': 18.0, 'ms_llm_decode': 42.0, 'pending_units': 1})
                    send_audio(g, seq, ep, True, [1234, -1234, 567, -567])
                    send_ctrl('unit_metrics', generation=g, session_id=sid, unit_seq=seq, epoch=ep, footprint_bytes=125000,
                              metrics={'ms_apm': 12.5, 'ms_llm_prefill': 18.0, 'ms_llm_decode': 42.0,
                                       'ms_tts': 95.5, 'ms_t2w_mel': 80.2, 'ms_t2w_vocoder': 65.1,
                                       'ms_unit_wall': 320.0, 'pending_units': 0, 'rtf': 0.32})
                    admitted += 1
                    if MODE == 'adaptive':
                        send_ctrl('input_credit', generation=gen, session_id=sid, epoch=epoch,
                                  next_unit_seq=admitted + 1, prefetch=False)
                    continue

                if MODE == 'unit':
                    if kind != 1:
                        assert kind == 4, f'expected kind=4, got {kind}'
                        seq = admitted + 1
                        if seq == 1:
                            text = '细看'.encode('utf-8')
                            expected = struct.pack('<QQQIIIII', gen, 1, epoch, 1, 4, 16000, 66000, 6)
                            expected += struct.pack('<h', -1234) * 16000 + bytes([0x3b]) * 66000 + text
                            metrics = {'ms_apm': 12.5, 'ms_llm_prefill': 18.0, 'vision_slices': 5}
                        elif seq == 2:
                            expected = struct.pack('<QQQIIIII', gen, 2, epoch, 0, 1, 0, 0, 15)
                            expected += '请看右下角'.encode('utf-8')
                            metrics = {'ms_llm_prefill': 15.0}
                        else:
                            assert seq == 3, f'unexpected push for unit {seq}'
                            expected = struct.pack('<QQQIIIII', gen, 3, epoch, 0, 2, 0, 3, 0)
                            expected += bytes([0x91, 0x8e, 0x42])
                            metrics = {'ms_llm_prefill': 16.0, 'vision_slices': 3}
                        assert body == expected, (seq, body[:44].hex(), expected[:44].hex(), len(body), len(expected))
                        admitted += 1
                        send_ctrl('decision', generation=gen, session_id=sid, unit_seq=seq, epoch=epoch,
                                  decision='listen', text='', metrics=metrics)
                        if seq < 3:
                            send_ctrl('input_credit', generation=gen, session_id=sid, epoch=epoch,
                                      next_unit_seq=seq + 1, prefetch=False)
                        continue

                req = json.loads(body.decode('utf-8'))
                op = req['op']
                if op == 'get_status':
                    assert 'generation' not in req
                    vision = {}
                    if MODE == 'vision':
                        vision = dict(vision_loaded=vision_loaded)
                        if sid:
                            vision.update(vision_tier=tier, vision_stride=stride)
                    send_ctrl('status', bundle_loaded=loaded, session_active=bool(sid), generation=gen,
                              footprint_bytes=124500 if sid else 22456, **vision)
                elif op == 'load_bundle':
                    send_ctrl('bundle_loading', stage='validating', progress=0.0)
                    if MODE == 'hang_load':
                        time.sleep(5.0)
                        sys.exit(1)
                    send_ctrl('bundle_loading', stage='llm', progress=0.25)
                    send_ctrl('bundle_loading', stage='warming_up')
                    loaded = True
                    if MODE == 'vision':
                        assert req['enable_vision'] is True
                        vision_loaded = True
                    send_ctrl('bundle_ready', footprint_bytes=123456)
                elif op == 'set_vision':
                    assert loaded and not sid and 'generation' not in req and req['enabled'] is False
                    vision_loaded = False
                    send_ctrl('vision_state', vision_loaded=False, ms_transition=3.5, footprint_bytes=123100)
                elif op == 'set_voice':
                    assert MODE == 'voice' and loaded and not sid
                    if req.get('reference_audio_path') == '/unreadable.wav':
                        send_ctrl('rejected', op='set_voice', reason='unreadable WAV', generation=gen)
                        continue
                    expected = {'v': 1, 'op': 'set_voice', 'reference_audio_path': '/voice sample.wav'}
                    source, metrics = 'default', {}
                    if 'prompt_cache_path' in req:
                        expected['prompt_cache_path'] = '/cache.gguf'
                        source, metrics = 'prompt_cache', {'ms_transition': 1.5, 'footprint_bytes': 123200}
                    if 'prompt_bundle_dir' in req:
                        expected['prompt_bundle_dir'] = '/prompts'
                        source, metrics = 'prompt_bundle', {'ms_transition': 2.5, 'footprint_bytes': 124200}
                    assert req == expected and not ('prompt_cache_path' in req and 'prompt_bundle_dir' in req), req
                    send_ctrl('voice_state', reference_audio_path=req['reference_audio_path'], prompt_source=source, **metrics)
                elif op == 'create_session':
                    gen += 1
                    epoch = 258 if MODE == 'unit' else 1
                    admitted = 0
                    sid = req['session_id']
                    if MODE == 'vision':
                        assert req['vision_tier'] == 'throttled' and req['vision_stride'] == 4
                        tier, stride = 'throttled', 4
                        vision_loaded = True
                    text_prompt = req.get('system_prompt', '')
                    if MODE == 'echo_tuning':
                        text_prompt = f"{req.get('llm_temperature')}:{req.get('tts_temperature')}:{req.get('max_new_speak_tokens_per_chunk')}:{req.get('listen_prob_scale')}"
                    send_ctrl('session_ready', generation=gen, session_id=sid, epoch=epoch, footprint_bytes=124000,
                              kv={'kv_used': 80, 'kv_capacity': 4096, 'kv_system_preserved': 80, 'dropped_turns': 0, 'dropped_units': 0})
                    if MODE == 'prefetch_idle':
                        send_ctrl('input_credit', generation=gen, session_id=sid,
                                  next_unit_seq=1, epoch=epoch, prefetch=True)
                        time.sleep(0.05)
                        send_ctrl('input_idle', generation=gen, session_id=sid,
                                  next_unit_seq=1, epoch=epoch)
                    else:
                        send_ctrl('input_credit', generation=gen, session_id=sid,
                                  next_unit_seq=1, epoch=epoch, prefetch=False)
                elif op == 'force_listen_on':
                    epoch += 1
                    send_ctrl('interrupted', generation=gen, session_id=sid, epoch=epoch)
                    send_ctrl('force_listen', generation=gen, session_id=sid, epoch=epoch, enabled=True)
                elif op == 'force_listen_off':
                    send_ctrl('force_listen', generation=gen, session_id=sid, epoch=epoch, enabled=False)
                elif op == 'update_runtime_params':
                    send_ctrl('runtime_params', generation=gen, listen_prob_scale=req['listen_prob_scale'])
                elif op == 'set_vision_tier':
                    assert req['generation'] == gen and req['tier'] == 'audio_only' and 'stride' not in req
                    send_ctrl('vision_state', generation=gen, session_id=sid, tier=tier, stride=stride,
                              vision_loaded=True, pending=True, footprint_bytes=125000)
                    tier, stride = 'audio_only', 0
                    vision_loaded = False
                    send_ctrl('vision_state', generation=gen, session_id=sid, tier=tier, stride=stride,
                              vision_loaded=False, ms_transition=2.5, footprint_bytes=124500)
                elif op == 'set_vision_policy':
                    assert MODE == 'adaptive' and req['generation'] == gen
                    assert req['auto_throttle_while_speaking'] is True
                    assert req['throttled_stride'] == 4 and req['idle_unload_units'] == 2
                    send_ctrl('vision_state', generation=gen, session_id=sid, tier='full', stride=1,
                              vision_loaded=True, requested_tier='full', effective_tier='full',
                              requested_stride=1, pressure=pressure, reason='user')
                elif op == 'set_pressure':
                    assert MODE == 'adaptive' and req['generation'] == gen
                    pressure = req['level']
                    critical = pressure == 'critical'
                    send_ctrl('vision_state', generation=gen, session_id=sid, requested_tier='full', requested_stride=1,
                              tier='audio_only' if critical else 'full', effective_tier='audio_only' if critical else 'full',
                              stride=0 if critical else 1, vision_loaded=not critical, pressure=pressure,
                              reason='pressure_critical' if critical else 'pressure_recover')
                    if critical:
                        epoch += 1
                        send_ctrl('suspended', generation=gen, session_id=sid, epoch=epoch)
                elif op == 'ack_playback':
                    assert req['generation'] == gen and req['epoch'] == 1 and req['unit_seq'] == 1
                    send_ctrl('playback_acked', generation=gen, unit_seq=req['unit_seq'],
                              epoch=req['epoch'], played_frames=req['played_frames'])
                elif op == 'suspend':
                    epoch += 1
                    send_ctrl('suspending', generation=gen, session_id='s', epoch=epoch)
                    if MODE == 'suspend_stale_audio':
                        # Late audio arriving while .pausing/.suspended must be dropped by ResidentHelperHost
                        send_audio(gen, 1, epoch, False, [111, -111])
                    epoch += 1
                    send_ctrl('suspended', generation=gen, session_id='s', epoch=epoch)
                elif op == 'resume':
                    if pressure == 'critical':
                        send_ctrl('rejected', op='resume', reason='cannot resume at critical pressure', generation=gen)
                        continue
                    kv = ({'kv_used': 94, 'kv_capacity': 4096, 'kv_system_preserved': 80, 'dropped_turns': 0,
                           'dropped_units': 0, 'kv_revision': 2, 'rolled_back_units': 1, 'rolled_back_tokens': 7}
                          if MODE == 'ack' else None)
                    send_ctrl('resumed', generation=gen, session_id=sid, epoch=epoch, footprint_bytes=124100, kv=kv)
                    send_ctrl('input_credit', generation=gen, session_id=sid,
                              next_unit_seq=admitted + 1, epoch=epoch, prefetch=False)
                elif op == 'finish':
                    send_ctrl('closed', generation=gen, session_id=sid, epoch=epoch,
                              admitted=admitted, committed=admitted, aborted=False, footprint_bytes=123600,
                              summary_metrics={'total_units': admitted, 'speak_units': admitted, 'listen_units': 0,
                                               'listen_with_tail_units': 0, 'dropped_turns': 0, 'dropped_units': 0,
                                               'kv_peak_used': 120, 'first_pcm_ms': 360.0, 'decision_p50_ms': 72.5,
                                               'decision_p95_ms': 72.5, 'unit_total_p50_ms': 320.0, 'unit_total_p95_ms': 320.0})
                    sid = ''
                elif op == 'unload_bundle':
                    loaded = False
                    send_ctrl('bundle_unloaded', footprint_bytes=25000)
                elif op == 'shutdown':
                    send_ctrl('bye')
                    sys.exit(0)

        main()
        """
        try script.write(to: scriptURL, atomically: true, encoding: .utf8)
        var attrs = try FileManager.default.attributesOfItem(atPath: scriptURL.path)
        attrs[.posixPermissions] = 0o755
        try FileManager.default.setAttributes(attrs, ofItemAtPath: scriptURL.path)
        return scriptURL
    }

    private func makeHostStream() -> (ResidentHelperHost, AsyncStream<ResidentHelperHost.Event>.Iterator) {
        let (stream, continuation) = AsyncStream<ResidentHelperHost.Event>.makeStream()
        let host = ResidentHelperHost { event in
            continuation.yield(event)
        }
        return (host, stream.makeAsyncIterator())
    }

    private func waitControl(_ expected: String, _ cursor: inout AsyncStream<ResidentHelperHost.Event>.Iterator) async throws -> [String: Any] {
        while let event = await cursor.next() {
            switch event {
            case .control(let fields):
                if fields["event"] as? String == expected {
                    return fields
                }
            case .audio:
                continue
            case .reaped(let status, let clean, let reason):
                XCTFail("Unexpected reaped(status=\(status), clean=\(clean), reason=\(String(describing: reason))) while waiting for \(expected)")
                throw CancellationError()
            case .unresponsive(let reason):
                XCTFail("Unexpected unresponsive(\(reason)) while waiting for \(expected)")
                throw CancellationError()
            }
        }
        XCTFail("Stream ended waiting for \(expected)")
        throw CancellationError()
    }

    private func waitReaped(_ cursor: inout AsyncStream<ResidentHelperHost.Event>.Iterator) async throws -> (Int32, Bool, String?) {
        while let event = await cursor.next() {
            switch event {
            case .reaped(let status, let clean, let reason):
                return (status, clean, reason)
            case .unresponsive(let reason):
                XCTFail("Unexpected unresponsive(\(reason)) while waiting for reaped")
                throw CancellationError()
            case .control, .audio:
                continue
            }
        }
        XCTFail("Stream ended waiting for reaped")
        throw CancellationError()
    }

    func testPlaybackAcknowledgementKeepsCreditAndAllowsPauseDrain() async throws {
        let exe = try makeMockHelper(mode: "ack")
        let (host, start) = makeHostStream()
        var cursor = start
        try host.launch(executable: exe, log: .standardError)
        _ = try await waitControl("hello", &cursor)
        XCTAssertThrowsError(try host.ackPlayback(unitSeq: 1, epoch: 1, playedFrames: 1))
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/model.gguf"), referenceAudio: URL(fileURLWithPath: "/voice.wav"))
        _ = try await waitControl("bundle_ready", &cursor)
        try host.createSession(.init(sessionId: "ack"))
        let ready = try await waitControl("session_ready", &cursor)
        guard case .sessionReady(_, _, _, let oldKv?, _) = ResidentHelperHost.ControlEvent.parse(ready) else {
            return XCTFail("missing legacy KV")
        }
        XCTAssertNil(oldKv.revision)
        XCTAssertNil(oldKv.rolledBackUnits)
        XCTAssertNil(oldKv.rolledBackTokens)
        _ = try await waitControl("input_credit", &cursor)
        try host.ackPlayback(unitSeq: 1, epoch: 1, playedFrames: 1)
        let active = try await waitControl("playback_acked", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(active), .playbackAcked(generation: 1, unitSeq: 1, epoch: 1, playedFrames: 1))
        try host.pushPCM(Data(repeating: 0, count: 32000)) // the ack did not spend the credit
        _ = try await waitControl("unit_metrics", &cursor)
        try host.suspend()
        try host.ackPlayback(unitSeq: 1, epoch: 1, playedFrames: 2) // .pausing, before reading the reply
        _ = try await waitControl("suspended", &cursor)
        let draining = try await waitControl("playback_acked", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(draining), .playbackAcked(generation: 1, unitSeq: 1, epoch: 1, playedFrames: 2))
        try host.ackPlayback(unitSeq: 1, epoch: 1, playedFrames: 4)
        let suspended = try await waitControl("playback_acked", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(suspended), .playbackAcked(generation: 1, unitSeq: 1, epoch: 1, playedFrames: 4))
        try host.resume()
        let resumed = try await waitControl("resumed", &cursor)
        guard case .resumed(_, _, _, let kv?, _) = ResidentHelperHost.ControlEvent.parse(resumed) else {
            return XCTFail("missing recovery telemetry")
        }
        XCTAssertEqual(kv.revision, 2)
        XCTAssertEqual(kv.rolledBackUnits, 1)
        XCTAssertEqual(kv.rolledBackTokens, 7)
        XCTAssertEqual(ResidentHelperHost.Event.control(resumed).kvTelemetry, kv)
        try host.finish()
        _ = try await waitControl("closed", &cursor)
        try host.shutdown()
        let (_, clean, _) = try await waitReaped(&cursor)
        XCTAssertTrue(clean)
    }

    func testFullSessionRoundTrip() async throws {
        let exe = try makeMockHelper(mode: "normal")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exe, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)

        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])
        let ready = try await waitControl("bundle_ready", &cursor)
        XCTAssertEqual(ready["footprint_bytes"] as? Int, 123456)

        try host.send("create_session", fields: ["session_id": "unit-test-1"])
        _ = try await waitControl("session_ready", &cursor)
        _ = try await waitControl("input_credit", &cursor)

        let pcm = Data(repeating: 0x01, count: 32000)
        try host.pushPCM(pcm)

        var sawDecision = false
        var sawAudio: ResidentHelperHost.Audio?
        while !(sawDecision && sawAudio != nil) {
            guard let ev = await cursor.next() else {
                return XCTFail("Stream ended before decision + audio")
            }
            switch ev {
            case .control(let fields):
                if fields["event"] as? String == "decision" {
                    XCTAssertEqual(fields["decision"] as? String, "speak")
                    XCTAssertEqual(fields["text"] as? String, "ok")
                    sawDecision = true
                }
            case .audio(let audio):
                sawAudio = audio
            default:
                XCTFail("Unexpected event: \(ev)")
            }
        }
        XCTAssertEqual(sawAudio?.generation, 1)
        XCTAssertEqual(sawAudio?.unitSeq, 1)
        XCTAssertEqual(sawAudio?.epoch, 1)
        XCTAssertEqual(sawAudio?.final, true)
        XCTAssertEqual(sawAudio?.pcm16le.count, 8)

        try host.send("finish")
        let closed = try await waitControl("closed", &cursor)
        XCTAssertEqual(closed["committed"] as? Int, 1)

        try host.send("shutdown")
        _ = try await waitControl("bye", &cursor)
        let (status, clean, reason) = try await waitReaped(&cursor)
        XCTAssertEqual(status, 0)
        XCTAssertTrue(clean)
        XCTAssertNil(reason)
    }

    func testClientPreconditionGuards() async throws {
        let exe = try makeMockHelper(mode: "normal")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exe, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)

        XCTAssertThrowsError(try host.send("create_session", fields: ["session_id": "s1"])) { err in
            XCTAssertEqual(err as? ResidentHelperHost.Failure, .invalidState)
        }

        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])
        _ = try await waitControl("bundle_ready", &cursor)
        try host.send("create_session", fields: ["session_id": "s1"])
        _ = try await waitControl("session_ready", &cursor)
        _ = try await waitControl("input_credit", &cursor)

        let shortPCM = Data(count: 100)
        XCTAssertThrowsError(try host.pushPCM(shortPCM)) { err in
            XCTAssertEqual(err as? ResidentHelperHost.Failure, .invalidFrame)
        }

        let invalidUnits: [(String, () throws -> Void)] = [
            ("empty", { try host.pushUnit() }),
            ("empty data", { try host.pushUnit(pcm16le: Data(), imageBytes: Data(), userText: "") }),
            ("partial PCM", { try host.pushUnit(pcm16le: shortPCM, userText: "text") }),
            ("oversized image", { try host.pushUnit(imageBytes: Data(count: 4 * 1024 * 1024 + 1)) }),
            ("negative slice limit", { try host.pushUnit(maxSliceNums: -1, userText: "text") }),
            ("too many slices", { try host.pushUnit(maxSliceNums: 10, userText: "text") }),
            ("8193 UTF-8 bytes", { try host.pushUnit(userText: String(repeating: "界", count: 2731)) }),
            ("embedded NUL", { try host.pushUnit(userText: "a\0b") }),
        ]
        for (name, push) in invalidUnits {
            XCTAssertThrowsError(try push(), name) { err in
                XCTAssertEqual(err as? ResidentHelperHost.Failure, .invalidFrame, name)
            }
        }

        let validPCM = Data(count: 32000)
        try host.pushPCM(validPCM) // Invalid kind=4 attempts did not consume the shared credit.
        XCTAssertThrowsError(try host.pushPCM(validPCM)) { err in
            XCTAssertEqual(err as? ResidentHelperHost.Failure, .missingCredit)
        }

        try host.send("finish")
        _ = try await waitControl("closed", &cursor)
        try host.send("shutdown")
        _ = try await waitReaped(&cursor)
    }

    func testPushUnitFramesAndSharedCredit() async throws {
        typealias Host = ResidentHelperHost
        let (host, start) = makeHostStream()
        var cursor = start
        addTeardownBlock { await MainActor.run { host.terminate() } }
        try host.launch(executable: makeMockHelper(mode: "unit"), log: .standardError, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        XCTAssertThrowsError(try host.pushUnit(userText: "no session")) {
            XCTAssertEqual($0 as? Host.Failure, .missingCredit)
        }
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/model.gguf"), referenceAudio: URL(fileURLWithPath: "/voice.wav"))
        _ = try await waitControl("bundle_ready", &cursor)
        try host.createSession(.init(sessionId: "units", visionTier: .full))
        _ = try await waitControl("input_credit", &cursor)

        let pcm = Data((0..<16000).flatMap { _ in [UInt8(0x2e), UInt8(0xfb)] }) // -1234 PCM16LE
        try host.pushUnit(pcm16le: pcm, imageBytes: Data(repeating: 0x3b, count: 66000), maxSliceNums: 4,
                          userText: "细看", forceListen: true)
        XCTAssertThrowsError(try host.pushPCM(pcm)) {
            XCTAssertEqual($0 as? Host.Failure, .missingCredit)
        }
        let mixed = try await waitControl("decision", &cursor)
        XCTAssertEqual(Host.ControlEvent.parse(mixed), .decision(generation: 1, sessionId: "units", epoch: 258,
            unitSeq: 1, decision: .listen, text: "", kv: nil, metrics: .init(msApm: 12.5, msLlmPrefill: 18, visionSlices: 5)))
        _ = try await waitControl("input_credit", &cursor)

        try host.pushUnit(pcm16le: nil, userText: "请看右下角")
        XCTAssertThrowsError(try host.pushUnit(userText: "no second credit")) {
            XCTAssertEqual($0 as? Host.Failure, .missingCredit)
        }
        let textOnly = try await waitControl("decision", &cursor)
        XCTAssertEqual(Host.ControlEvent.parse(textOnly), .decision(generation: 1, sessionId: "units", epoch: 258,
            unitSeq: 2, decision: .listen, text: "", kv: nil, metrics: .init(msLlmPrefill: 15)))
        _ = try await waitControl("input_credit", &cursor)

        try host.pushUnit(pcm16le: nil, imageBytes: Data([0x91, 0x8e, 0x42]), maxSliceNums: 2, userText: "")
        let imageOnly = try await waitControl("decision", &cursor)
        XCTAssertEqual(Host.ControlEvent.parse(imageOnly), .decision(generation: 1, sessionId: "units", epoch: 258,
            unitSeq: 3, decision: .listen, text: "", kv: nil, metrics: .init(msLlmPrefill: 16, visionSlices: 3)))
        XCTAssertThrowsError(try host.pushUnit(userText: "still no credit")) {
            XCTAssertEqual($0 as? Host.Failure, .missingCredit)
        }

        try host.finish()
        let closed = try await waitControl("closed", &cursor)
        XCTAssertEqual(closed["admitted"] as? Int, 3)
        try host.shutdown()
        let (status, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(status, 0)
        XCTAssertTrue(clean)
    }

    func testSuspendResumeAndPrefetchIdleTimerPause() async throws {
        // Test prefetch + input_idle suspends watchdog even with tight timeout (0.2s)
        let exeIdle = try makeMockHelper(mode: "prefetch_idle")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exeIdle, log: FileHandle.nullDevice, operationTimeout: 0.2)
        _ = try await waitControl("hello", &cursor)
        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])
        _ = try await waitControl("bundle_ready", &cursor)
        try host.send("create_session", fields: ["session_id": "idle-s"])
        _ = try await waitControl("session_ready", &cursor)
        let credit = try await waitControl("input_credit", &cursor)
        XCTAssertEqual(credit["prefetch"] as? Bool, true)
        _ = try await waitControl("input_idle", &cursor)

        // Wait longer than operationTimeout; timer must remain paused after input_idle
        try await Task.sleep(nanoseconds: 350_000_000)
        try host.send("finish")
        _ = try await waitControl("closed", &cursor)
        try host.send("shutdown")
        let (_, clean1, _) = try await waitReaped(&cursor)
        XCTAssertTrue(clean1)

        // Test suspend revokes credit, drops late audio during .pausing, and resume restores .active
        let exePause = try makeMockHelper(mode: "suspend_stale_audio")
        try host.launch(executable: exePause, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])
        _ = try await waitControl("bundle_ready", &cursor)
        try host.send("create_session", fields: ["session_id": "pause-s"])
        _ = try await waitControl("session_ready", &cursor)
        _ = try await waitControl("input_credit", &cursor)

        try host.send("suspend")
        XCTAssertThrowsError(try host.pushPCM(Data(count: 32000))) { err in
            XCTAssertEqual(err as? ResidentHelperHost.Failure, .missingCredit)
        }

        // waitControl fails if unexpected? No, waitControl skips audio frames; check explicitly no .audio is emitted before .suspended
        var sawAudioWhilePausing = false
        while let ev = await cursor.next() {
            if case .audio = ev { sawAudioWhilePausing = true }
            if case .control(let f) = ev, f["event"] as? String == "suspended" { break }
        }
        XCTAssertFalse(sawAudioWhilePausing)

        try host.send("resume")
        _ = try await waitControl("resumed", &cursor)
        _ = try await waitControl("input_credit", &cursor)
        try host.send("finish")
        _ = try await waitControl("closed", &cursor)
        try host.send("shutdown")
        let (_, clean2, _) = try await waitReaped(&cursor)
        XCTAssertTrue(clean2)
    }

    func testBadAudioIdentityForcesTermination() async throws {
        let exe = try makeMockHelper(mode: "bad_audio_identity")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exe, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])
        _ = try await waitControl("bundle_ready", &cursor)
        try host.send("create_session", fields: ["session_id": "bad-audio"])
        _ = try await waitControl("session_ready", &cursor)
        _ = try await waitControl("input_credit", &cursor)

        try host.pushPCM(Data(count: 32000))
        let (status, clean, reason) = try await waitReaped(&cursor)
        XCTAssertEqual(status, SIGKILL)
        XCTAssertFalse(clean)
        XCTAssertEqual(reason, "invalid_audio_identity")
    }

    func testWatchdogTimeoutAndReapBeforeRestart() async throws {
        let exeHang = try makeMockHelper(mode: "hang_load")
        let exeOk = try makeMockHelper(mode: "normal")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exeHang, log: FileHandle.nullDevice, operationTimeout: 0.3)
        _ = try await waitControl("hello", &cursor)
        try host.send("load_bundle", fields: ["model_path": "/tmp/m.gguf", "reference_audio_path": "/tmp/r.wav"])

        XCTAssertThrowsError(try host.launch(executable: exeOk, log: FileHandle.nullDevice, operationTimeout: 5)) { err in
            XCTAssertEqual(err as? ResidentHelperHost.Failure, .busy)
        }

        let (status, clean, reason) = try await waitReaped(&cursor)
        XCTAssertEqual(status, SIGKILL)
        XCTAssertFalse(clean)
        XCTAssertEqual(reason, "command_timeout")

        try host.launch(executable: exeOk, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        try host.send("shutdown")
        let (status2, clean2, reason2) = try await waitReaped(&cursor)
        XCTAssertEqual(status2, 0)
        XCTAssertTrue(clean2)
        XCTAssertNil(reason2)
    }

    func testCriticalPressureRevokesCreditAndNeedsExplicitResume() async throws {
        let (host, start) = makeHostStream()
        var cursor = start
        addTeardownBlock { await MainActor.run { host.terminate() } }
        try host.launch(executable: makeMockHelper(mode: "adaptive"), log: .standardError, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        let policy = ResidentHelperHost.VisionPolicy(autoThrottleWhileSpeaking: true, throttledStride: 4, idleUnloadUnits: 2)
        XCTAssertThrowsError(try host.setVisionPolicy(policy))
        XCTAssertThrowsError(try host.setPressure(.critical))
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/model.gguf"), referenceAudio: URL(fileURLWithPath: "/voice.wav"))
        _ = try await waitControl("bundle_ready", &cursor)
        try host.createSession(.init(sessionId: "adaptive", visionTier: .full))
        _ = try await waitControl("input_credit", &cursor)
        try host.setVisionPolicy(policy)
        let configured = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(ResidentHelperHost.Event.control(configured).visionDetail?.requestedTier, .full)
        try host.pushPCM(Data(count: 32000)) // policy did not consume the outstanding credit
        _ = try await waitControl("unit_metrics", &cursor)
        let oldCredit = try await waitControl("input_credit", &cursor)
        XCTAssertEqual(oldCredit["next_unit_seq"] as? UInt64, 2)

        try host.setPressure(.critical)
        let critical = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(ResidentHelperHost.VisionDetail.parse(critical)?.pressure, .critical)
        let suspended = try await waitControl("suspended", &cursor)
        XCTAssertEqual(suspended["epoch"] as? UInt64, 2)
        try host.resume()
        let rejected = try await waitControl("rejected", &cursor)
        XCTAssertEqual(rejected["op"] as? String, "resume")
        try host.setPressure(.nominal)
        let recovered = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(ResidentHelperHost.VisionDetail.parse(recovered)?.reason, .pressureRecover)
        try host.setVisionPolicy(policy) // accepted in suspended state
        _ = try await waitControl("vision_state", &cursor)
        XCTAssertThrowsError(try host.pushPCM(Data(count: 32000))) {
            XCTAssertEqual($0 as? ResidentHelperHost.Failure, .missingCredit)
        }
        try host.resume()
        _ = try await waitControl("resumed", &cursor)
        let credit = try await waitControl("input_credit", &cursor)
        XCTAssertEqual(credit["epoch"] as? UInt64, 2)
        XCTAssertEqual(credit["next_unit_seq"] as? UInt64, 2)
        try host.finish()
        _ = try await waitControl("closed", &cursor)
        try host.shutdown()
        let (exit, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(exit, 0)
        XCTAssertTrue(clean)
    }

    func testSystemPressureMonitorMapsAndDeduplicatesBothSignals() async {
        final class Source: SystemPressureSource {
            var thermalState = ProcessInfo.ThermalState.nominal
            var isLowPowerModeEnabled = false
        }
        let source = Source(), center = NotificationCenter()
        typealias Pressure = ResidentHelperHost.PressureLevel
        var observed: [Pressure] = []
        let notified = expectation(description: "native notification triggers refresh")
        let monitor = SystemPressureMonitor(source: source, notificationCenter: center) { level in
            observed.append(level)
            if observed.count == 7 { notified.fulfill() }
        }
        let signals: [(ProcessInfo.ThermalState, Bool)] = [
            (.nominal, false), (.nominal, true), (.fair, true), (.fair, false),
            (.serious, false), (.serious, true), (.critical, true), (.critical, false),
            (.nominal, true), (.nominal, false),
        ]
        for (thermal, lowPower) in signals {
            source.thermalState = thermal
            source.isLowPowerModeEnabled = lowPower
            monitor.refresh()
        }
        XCTAssertEqual(observed, [.nominal, .fair, .serious, .critical, .fair, .nominal])
        source.isLowPowerModeEnabled = true
        center.post(name: .NSProcessInfoPowerStateDidChange, object: nil)
        await fulfillment(of: [notified], timeout: 2)
        XCTAssertEqual(monitor.currentLevel, .fair)
        XCTAssertEqual(observed.last, .fair)
    }

    func testL1VisionIndicatorUsesOnlyActualFrameTelemetry() throws {
        typealias Host = ResidentHelperHost
        let fields: [String: Any] = ["v": 1, "event": "vision_state", "vision_loaded": true,
                                     "effective_tier": "throttled", "requested_tier": "full", "requested_stride": 1,
                                     "stride": 3, "pressure": "fair", "reason": "pressure_fair"]
        let vision = try XCTUnwrap(Host.Event.control(fields).visionDetail)
        let frames: [(String?, Host.VisionFrameStatus?)] = [
            ("encoded", .encoded), ("skipped_throttled", .skippedThrottled), ("skipped_audio_only", .skippedAudioOnly), (nil, nil),
        ]
        for (wire, expected) in frames {
            let metrics: [String: Any] = wire.map { ["vision_frame": $0] } ?? [:]
            let event = Host.ControlEvent.parse(["v": 1, "event": "unit_metrics", "generation": 1,
                                                 "session_id": "s", "epoch": 1, "unit_seq": 1, "metrics": metrics])
            guard case .unitMetrics(_, _, _, _, let decoded, _) = event else { return XCTFail("metrics missing") }
            XCTAssertEqual(decoded.visionFrame, expected)
            let indicator = Host.L1VisionIndicator(isPreviewActive: true, isSessionActive: true,
                                                  vision: vision, frameStatus: decoded.visionFrame)
            XCTAssertTrue(indicator.isPreviewActive)
            XCTAssertEqual(indicator.isModelSeeingFrames, expected == .encoded)
            XCTAssertTrue(indicator.visionLoaded)
            XCTAssertEqual(indicator.requestedTier, .full)
            XCTAssertEqual(indicator.effectiveTier, .throttled)
            XCTAssertEqual(indicator.reason, .pressureFair)
            XCTAssertEqual(indicator.pressure, .fair)
        }
        XCTAssertFalse(Host.L1VisionIndicator(isPreviewActive: true, isSessionActive: false,
                                              vision: vision, frameStatus: .encoded).isModelSeeingFrames)
        XCTAssertTrue(Host.L1VisionIndicator(isPreviewActive: false, isSessionActive: true,
                                             vision: vision, frameStatus: .encoded).isModelSeeingFrames)
    }

    func testVisionControlsAndMediaFramePreserveCredit() async throws {
        typealias Control = ResidentHelperHost.ControlEvent
        let (host, start) = makeHostStream()
        var cursor = start
        addTeardownBlock { await MainActor.run { host.terminate() } }
        try host.launch(executable: makeMockHelper(mode: "vision"), log: .standardError, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        XCTAssertThrowsError(try host.setVision(enabled: true))
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/model.gguf"),
                            referenceAudio: URL(fileURLWithPath: "/voice.wav"), options: .init(enableVision: true))
        _ = try await waitControl("bundle_ready", &cursor)
        try host.setVision(enabled: false)
        let idle = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(Control.parse(idle), .visionState(generation: nil, sessionId: nil, visionLoaded: false,
                                                        tier: nil, stride: nil, msTransition: 3.5, footprintBytes: 123100))

        try host.createSession(.init(sessionId: "camera", visionTier: .throttled, visionStride: 4))
        _ = try await waitControl("input_credit", &cursor)
        XCTAssertThrowsError(try host.setVision(enabled: false))
        try host.setVisionTier(.audioOnly)
        let pending = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(Control.parse(pending), .visionState(generation: 1, sessionId: "camera", visionLoaded: true,
                                                            tier: .throttled, stride: 4, msTransition: nil,
                                                            footprintBytes: 125000, pending: true))
        let completed = try await waitControl("vision_state", &cursor)
        XCTAssertEqual(Control.parse(completed), .visionState(generation: 1, sessionId: "camera", visionLoaded: false,
                                                              tier: .audioOnly, stride: 0, msTransition: 2.5, footprintBytes: 124500))
        try host.getStatus()
        let status = try await waitControl("status", &cursor)
        XCTAssertEqual(Control.parse(status), .status(bundleLoaded: true, sessionActive: true, generation: 1,
                                                      footprintBytes: 124500, visionLoaded: false, visionTier: .audioOnly, visionStride: 0))

        let pcm = Data(repeating: 0x2a, count: 32000)
        XCTAssertThrowsError(try host.pushMedia(pcm16le: pcm, imageBytes: Data(count: 4 * 1024 * 1024 + 1)))
        try host.pushMedia(pcm16le: pcm, imageBytes: Data(repeating: 0x3b, count: 66000), forceListen: true)
        _ = try await waitControl("unit_metrics", &cursor)
        try host.finish()
        _ = try await waitControl("closed", &cursor)
        try host.shutdown()
        let (exit, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(exit, 0)
        XCTAssertTrue(clean)
    }

    func testVoiceProfilesRequireIdleBundleAndRoundTripOnWire() async throws {
        typealias Host = ResidentHelperHost
        let (host, start) = makeHostStream()
        var cursor = start
        addTeardownBlock { await MainActor.run { host.terminate() } }
        try host.launch(executable: makeMockHelper(mode: "voice"), log: .standardError, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        let voice = URL(fileURLWithPath: "/voice sample.wav")
        let cache = URL(fileURLWithPath: "/cache.gguf")
        let bundle = URL(fileURLWithPath: "/prompts", isDirectory: true)
        let remote = try XCTUnwrap(URL(string: "https://example.test/voice.wav"))
        XCTAssertThrowsError(try host.setVoice(.init(referenceAudio: voice))) {
            XCTAssertEqual($0 as? Host.Failure, .invalidState)
        }
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/model.gguf"), referenceAudio: voice)
        _ = try await waitControl("bundle_ready", &cursor)
        let invalid: [Host.VoiceProfile] = [
            .init(referenceAudio: voice, promptCache: cache, promptBundleDirectory: bundle),
            .init(referenceAudio: remote), .init(referenceAudio: voice, promptCache: remote),
            .init(referenceAudio: voice, promptBundleDirectory: remote),
        ]
        for profile in invalid {
            XCTAssertThrowsError(try host.setVoice(profile)) { XCTAssertEqual($0 as? Host.Failure, .invalidState) }
        }

        let profiles: [(Host.VoiceProfile, String, Double?, UInt64?)] = [
            (.init(referenceAudio: voice), "default", nil, nil),
            (.init(referenceAudio: voice, promptCache: cache), "prompt_cache", 1.5, 123200),
            (.init(referenceAudio: voice, promptBundleDirectory: bundle), "prompt_bundle", 2.5, 124200),
        ]
        for (profile, source, ms, bytes) in profiles {
            try host.setVoice(profile)
            let event = Host.Event.control(try await waitControl("voice_state", &cursor))
            let detail = try XCTUnwrap(event.voiceDetail)
            XCTAssertEqual(detail.referenceAudioPath, "/voice sample.wav")
            XCTAssertEqual(detail.promptSource, source)
            XCTAssertEqual(detail.transitionMs, ms)
            XCTAssertEqual(detail.footprintBytes, bytes)
            XCTAssertNil(event.decodedControl) // Existing exhaustive ControlEvent switches are unchanged.
        }

        try host.setVoice(.init(referenceAudio: URL(fileURLWithPath: "/unreadable.wav")))
        try host.createSession(.init(sessionId: "voice"))
        let rejected = try await waitControl("rejected", &cursor)
        XCTAssertEqual(rejected["op"] as? String, "set_voice")
        let ready = try await waitControl("session_ready", &cursor)
        XCTAssertNil(Host.Event.control(ready).voiceDetail)
        XCTAssertThrowsError(try host.setVoice(.init(referenceAudio: voice))) {
            XCTAssertEqual($0 as? Host.Failure, .invalidState)
        }
        try host.finish()
        _ = try await waitControl("closed", &cursor)
        try host.shutdown()
        let (status, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(status, 0)
        XCTAssertTrue(clean)
    }

    func testTypedSessionOptionsAndMetricsDecoding() async throws {
        typealias Control = ResidentHelperHost.ControlEvent
        let exe = try makeMockHelper(mode: "normal")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exe, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)

        try host.getStatus()
        let initialStatus = try await waitControl("status", &cursor)
        XCTAssertEqual(Control.parse(initialStatus), .status(bundleLoaded: false, sessionActive: false, generation: 0, footprintBytes: 22456))

        try host.loadBundle(
            modelPath: URL(fileURLWithPath: "/tmp/m.gguf"),
            referenceAudio: URL(fileURLWithPath: "/tmp/r.wav"),
            options: ResidentHelperHost.BundleLoadOptions(nCtx: 4096, nGpuLayers: 99, nThreads: 4, token2wavDevice: "gpu:0")
        )
        let validation = try await waitControl("bundle_loading", &cursor)
        let llm = try await waitControl("bundle_loading", &cursor)
        let warmup = try await waitControl("bundle_loading", &cursor)
        XCTAssertEqual(Control.parse(validation), .bundleLoading(stage: "validating", progress: 0))
        XCTAssertEqual(Control.parse(llm), .bundleLoading(stage: "llm", progress: 0.25))
        XCTAssertEqual(Control.parse(warmup), .bundleLoading(stage: "warming_up", progress: nil))
        let loaded = try await waitControl("bundle_ready", &cursor)
        XCTAssertEqual(Control.parse(loaded), .bundleReady(footprintBytes: 123456))

        try host.createSession(ResidentHelperHost.SessionOptions(
            sessionId: "typed-1",
            systemPrompt: "sys",
            startupListen: 1,
            overlapEncode: true,
            listenProbScale: 1.5,
            maxNewSpeakTokensPerChunk: 20,
            llmTemperature: 0.4,
            ttsTemperature: 0.6
        ))
        let ready = try await waitControl("session_ready", &cursor)
        guard case .sessionReady(_, _, _, let kv, let readyFootprint) = Control.parse(ready) else {
            return XCTFail("Missing typed session_ready")
        }
        XCTAssertEqual(kv?.used, 80)
        XCTAssertEqual(readyFootprint, 124000)
        _ = try await waitControl("input_credit", &cursor)
        try host.suspend()
        _ = try await waitControl("suspended", &cursor)
        try host.resume()
        let resumed = try await waitControl("resumed", &cursor)
        XCTAssertEqual(Control.parse(resumed), .resumed(generation: 1, sessionId: "typed-1", epoch: 3, kv: nil, footprintBytes: 124100))
        _ = try await waitControl("input_credit", &cursor)
        try host.getStatus()
        let activeStatus = try await waitControl("status", &cursor)
        XCTAssertEqual(Control.parse(activeStatus), .status(bundleLoaded: true, sessionActive: true, generation: 1, footprintBytes: 124500))
        // A status reply must not consume the input credit.
        try host.pushPCM(Data(count: 32000))

        var decodedDecision: ResidentHelperHost.UnitMetrics?
        var decodedFinalMetrics: ResidentHelperHost.UnitMetrics?
        while decodedFinalMetrics == nil {
            guard let ev = await cursor.next() else {
                return XCTFail("Stream ended before unit_metrics")
            }
            if case .reaped = ev { return XCTFail("Helper exited unexpectedly") }
            if case .unresponsive(let reason) = ev { return XCTFail("Helper unresponsive: \(reason)") }
            if let ctrl = ev.decodedControl {
                switch ctrl {
                case .decision(_, _, _, _, let kind, let text, let kv, let metrics):
                    XCTAssertEqual(kind, .speak)
                    XCTAssertEqual(text, "ok")
                    XCTAssertNil(kv)
                    decodedDecision = metrics
                case .unitMetrics(_, _, _, _, let metrics, let footprint):
                    XCTAssertEqual(footprint, 125000)
                    decodedFinalMetrics = metrics
                default:
                    break
                }
            }
        }
        XCTAssertEqual(decodedDecision?.msApm, 12.5)
        XCTAssertEqual(decodedDecision?.msLlmPrefill, 18.0)
        XCTAssertEqual(decodedDecision?.msLlmDecode, 42.0)
        XCTAssertEqual(decodedDecision?.pendingUnits, 1)
        XCTAssertNil(decodedDecision?.msVpm)
        XCTAssertNil(decodedDecision?.msTts)

        XCTAssertEqual(decodedFinalMetrics?.msTts, 95.5)
        XCTAssertEqual(decodedFinalMetrics?.msT2wMel, 80.2)
        XCTAssertEqual(decodedFinalMetrics?.msT2wVocoder, 65.1)
        XCTAssertEqual(decodedFinalMetrics?.msUnitWall, 320.0)
        XCTAssertEqual(decodedFinalMetrics?.pendingUnits, 0)
        XCTAssertEqual(decodedFinalMetrics?.rtf, 0.32)
        XCTAssertNil(decodedFinalMetrics?.visionSlices) // Legacy Helpers omit this metric.

        try host.finish()
        let closed = try await waitControl("closed", &cursor)
        guard case .closed(_, _, _, 1, 1, false, let summary?, let closedFootprint) = Control.parse(closed) else {
            return XCTFail("Missing typed closed summary")
        }
        XCTAssertEqual(closedFootprint, 123600)
        XCTAssertEqual(summary, ResidentHelperHost.SessionSummaryMetrics(
            totalUnits: 1, speakUnits: 1, listenUnits: 0, listenWithTailUnits: 0,
            droppedTurns: 0, droppedUnits: 0, kvPeakUsed: 120, firstPcmMs: 360,
            decisionP50Ms: 72.5, decisionP95Ms: 72.5, unitTotalP50Ms: 320, unitTotalP95Ms: 320
        ))
        try host.unloadBundle()
        let unloaded = try await waitControl("bundle_unloaded", &cursor)
        XCTAssertEqual(Control.parse(unloaded), .bundleUnloaded(footprintBytes: 25000))
        try host.shutdown()
        let (status, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(status, 0)
        XCTAssertTrue(clean)
    }

    func testTypedLifecycleCommands() async throws {
        let exe = try makeMockHelper(mode: "normal")
        let host: ResidentHelperHost
        var cursor: AsyncStream<ResidentHelperHost.Event>.Iterator
        (host, cursor) = makeHostStream()
        addTeardownBlock { await MainActor.run { host.terminate() } }

        try host.launch(executable: exe, log: FileHandle.nullDevice, operationTimeout: 5)
        _ = try await waitControl("hello", &cursor)
        try host.loadBundle(modelPath: URL(fileURLWithPath: "/tmp/m.gguf"), referenceAudio: URL(fileURLWithPath: "/tmp/r.wav"))
        _ = try await waitControl("bundle_ready", &cursor)
        try host.createSession(ResidentHelperHost.SessionOptions(sessionId: "typed-lifecycle"))
        _ = try await waitControl("session_ready", &cursor)
        _ = try await waitControl("input_credit", &cursor)

        try host.suspend()
        _ = try await waitControl("suspended", &cursor)
        try host.resume()
        _ = try await waitControl("resumed", &cursor)
        _ = try await waitControl("input_credit", &cursor)
        try host.setForceListen(true)
        _ = try await waitControl("interrupted", &cursor)
        let flOn = try await waitControl("force_listen", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(flOn),
                       .forceListenChanged(generation: 1, sessionId: "typed-lifecycle", epoch: 4, enabled: true))
        try host.setForceListen(false)
        let flOff = try await waitControl("force_listen", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(flOff),
                       .forceListenChanged(generation: 1, sessionId: "typed-lifecycle", epoch: 4, enabled: false))
        try host.updateRuntimeParams(ResidentHelperHost.RuntimeParams(listenProbScale: 2.25))
        let rp = try await waitControl("runtime_params", &cursor)
        XCTAssertEqual(ResidentHelperHost.ControlEvent.parse(rp),
                       .runtimeParamsUpdated(generation: 1, listenProbScale: 2.25))
        try host.finish()
        _ = try await waitControl("closed", &cursor)
        try host.shutdown()
        let (status, clean, _) = try await waitReaped(&cursor)
        XCTAssertEqual(status, 0)
        XCTAssertTrue(clean)
    }

    func testSummaryOmissionsAndLegacyClosedDecodeAsNil() throws {
        typealias Control = ResidentHelperHost.ControlEvent
        var closed: [String: Any] = ["event": "closed", "v": 1, "generation": 1, "session_id": "abort",
                                    "epoch": 2, "admitted": 0, "committed": 0, "aborted": true]
        XCTAssertEqual(Control.parse(closed), .closed(generation: 1, sessionId: "abort", epoch: 2,
            admitted: 0, committed: 0, aborted: true, summaryMetrics: nil, footprintBytes: nil))
        closed["summary_metrics"] = ["total_units": 0, "speak_units": 0, "listen_units": 0, "listen_with_tail_units": 0]
        guard case .closed(_, _, _, _, _, _, let summary?, nil) = Control.parse(closed) else {
            return XCTFail("Missing typed abort summary")
        }
        XCTAssertEqual(summary, ResidentHelperHost.SessionSummaryMetrics(
            totalUnits: 0, speakUnits: 0, listenUnits: 0, listenWithTailUnits: 0,
            droppedTurns: nil, droppedUnits: nil, kvPeakUsed: nil, firstPcmMs: nil,
            decisionP50Ms: nil, decisionP95Ms: nil, unitTotalP50Ms: nil, unitTotalP95Ms: nil
        ))
        let status = try JSONSerialization.jsonObject(with: Data("""
            {"v":1,"event":"status","bundle_loaded":false,"session_active":false,"generation":18446744073709551615,"footprint_bytes":0.5}
            """.utf8)) as? [String: Any]
        XCTAssertEqual(Control.parse(try XCTUnwrap(status)), .status(
            bundleLoaded: false, sessionActive: false, generation: UInt64.max, footprintBytes: nil
        ))
    }
}

extension ResidentHelperHost.Failure: Equatable {
    public static func == (lhs: ResidentHelperHost.Failure, rhs: ResidentHelperHost.Failure) -> Bool {
        switch (lhs, rhs) {
        case (.busy, .busy), (.invalidState, .invalidState), (.invalidFrame, .invalidFrame),
             (.missingCredit, .missingCredit), (.backpressure, .backpressure):
            return true
        case (.pipe(let a), .pipe(let b)):
            return a == b
        default:
            return false
        }
    }
}
