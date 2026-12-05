import Foundation

@MainActor public protocol SystemPressureSource {
    var thermalState: ProcessInfo.ThermalState { get }
    var isLowPowerModeEnabled: Bool { get }
}

extension ProcessInfo: SystemPressureSource {}

/// Publishes the initial pressure and subsequent changes on the main actor.
/// The App forwards changes while a session exists, and applies `currentLevel`
/// at each sessionReady. Neither the monitor nor pressure recovery sends Resume.
@MainActor public final class SystemPressureMonitor {
    private let source: any SystemPressureSource
    private let center: NotificationCenter
    private let onChange: (ResidentHelperHost.PressureLevel) -> Void
    private var observers: [NSObjectProtocol] = []
    public private(set) var currentLevel: ResidentHelperHost.PressureLevel

    public init(source: any SystemPressureSource = ProcessInfo.processInfo,
                notificationCenter: NotificationCenter = .default,
                onChange: @escaping (ResidentHelperHost.PressureLevel) -> Void) {
        self.source = source
        self.center = notificationCenter
        self.onChange = onChange
        currentLevel = Self.map(thermalState: source.thermalState, lowPowerMode: source.isLowPowerModeEnabled)
        for name in [ProcessInfo.thermalStateDidChangeNotification, .NSProcessInfoPowerStateDidChange] {
            observers.append(center.addObserver(forName: name, object: nil, queue: nil) { [weak self] _ in
                Task { @MainActor in self?.refresh() }
            })
        }
        onChange(currentLevel)
        refresh()
    }

    deinit { for observer in observers { center.removeObserver(observer) } }

    public func refresh() {
        let level = Self.map(thermalState: source.thermalState, lowPowerMode: source.isLowPowerModeEnabled)
        guard level != currentLevel else { return }
        currentLevel = level
        onChange(level)
    }

    private static func map(thermalState: ProcessInfo.ThermalState, lowPowerMode: Bool) -> ResidentHelperHost.PressureLevel {
        switch thermalState {
        case .critical: return .critical
        case .serious: return .serious
        case .fair: return .fair
        case .nominal: return lowPowerMode ? .fair : .nominal
        @unknown default: return lowPowerMode ? .fair : .nominal
        }
    }
}
