// Check the fixed-size buffers of the pinned Token2Mel DiT bridge before running it.
// A compute plan reports preferred placement, not the actual execution in a trace.
import CoreML
import Foundation

func stop(_ message: String) -> Never {
    FileHandle.standardError.write(Data(("dit-preflight: " + message + "\n").utf8))
    exit(1)
}

let args = Array(CommandLine.arguments.dropFirst())
let devices = MLModel.availableComputeDevices
func deviceName(_ device: MLComputeDevice) -> String {
    switch device {
    case .cpu: "CPU"
    case .gpu: "GPU"
    case .neuralEngine: "Neural Engine"
    @unknown default: "unknown"
    }
}
print("Core ML devices: \(devices.map(deviceName).joined(separator: ", "))")
if args == ["--devices"] { exit(0) }
guard args.count == 1 else { stop("usage: dit-preflight MODEL.mlmodelc | --devices") }
let url = URL(fileURLWithPath: args[0])
var directory: ObjCBool = false
guard url.pathExtension == "mlmodelc", FileManager.default.fileExists(atPath: url.path, isDirectory: &directory), directory.boolValue else {
    stop("compiled DiT model bundle not found: \(url.path); compile a pinned .mlpackage into a fresh directory")
}
guard devices.contains(where: { if case .neuralEngine = $0 { true } else { false } }) else { stop("no Core ML Neural Engine device") }

let cfg = MLModelConfiguration()
cfg.computeUnits = .cpuAndNeuralEngine
let model = try MLModel(contentsOf: url, configuration: cfg)
let desc = model.modelDescription
let feature = [2, 80, 56], cnn = [32, 1024, 2], att = [32, 8, 600, 128]
let inputs = ["x": feature, "mu": feature, "cond": feature, "t": [2], "spks": [2, 80],
              "cnn_cache_in": cnn, "att_cache_in": att, "attn_mask": [2, 56, 656]]
let outputs = ["feat": feature, "cnn_cache_out": cnn, "att_cache_out": att]
func fixed(_ constraint: MLMultiArrayShapeConstraint, _ shape: [Int]) -> Bool {
    switch constraint.type {
    case .unspecified: true
    case .enumerated: constraint.enumeratedShapes.map { $0.map(\.intValue) } == [shape]
    case .range: constraint.sizeRangeForDimension.map(\.rangeValue) == shape.map { NSRange(location: $0, length: 1) }
    @unknown default: false
    }
}
func check(_ expected: [String: [Int]], _ actual: [String: MLFeatureDescription], output: Bool) {
    guard Set(actual.keys) == Set(expected.keys) else {
        stop("\(output ? "output" : "input") features differ: \(actual.keys.sorted())")
    }
    for (name, shape) in expected {
        guard let constraint = actual[name]?.multiArrayConstraint else { stop("\(name) is not a multi-array") }
        guard constraint.shape.map(\.intValue) == shape, fixed(constraint.shapeConstraint, shape),
              constraint.dataType == .float32 || (output && constraint.dataType == .float16) else {
            stop("\(name) expected fixed \(shape); got shape=\(constraint.shape) constraint=\(constraint.shapeConstraint.type.rawValue) dtype=\(constraint.dataType.rawValue)")
        }
    }
}
check(inputs, desc.inputDescriptionsByName, output: false)
check(outputs, desc.outputDescriptionsByName, output: true)
if let metadata = desc.metadata[.creatorDefinedKey] as? [String: String] {
    for (key, value) in ["depth": 16, "chunk_size": 56, "max_cache_len": 600, "num_heads": 8, "head_dim": 64, "out_channels": 80] {
        if let actual = metadata[key], Int(actual) != value { stop("metadata \(key)=\(actual), expected \(value)") }
    }
}
print("Pinned DiT I/O matches; compile-time placement plan (.cpuAndNeuralEngine):")
let plan = try await MLComputePlan.load(contentsOf: url, configuration: cfg)
guard case let .program(program) = plan.modelStructure, let main = program.functions["main"] else {
    stop("expected an ML Program with a main function")
}
var placement: [String: Int] = [:]
func visit(_ block: MLModelStructure.Program.Block) {
    for op in block.operations {
        let device = plan.deviceUsage(for: op).map { deviceName($0.preferred) } ?? "unassigned"
        placement[device, default: 0] += 1
        for nested in op.blocks { visit(nested) }
    }
}
visit(main.block)
for (name, count) in placement.sorted(by: { $0.key < $1.key }) { print("  \(name): \(count) operations") }
