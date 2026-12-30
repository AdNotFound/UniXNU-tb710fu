// SPDX-License-Identifier: BSD-2-Clause-Patent
import Combine
import Foundation
import ServiceManagement
import notify

enum OPDAudioIdleStatus: Equatable, Sendable {
    case off, pending, enabled, unavailable

    var title: String {
        switch self {
        case .off: return "已关闭"
        case .pending: return "等待系统批准，尚未启用"
        case .enabled: return "已获系统批准"
        case .unavailable: return "不可用，请检查控制中心是否完整安装"
        }
    }

    func accepts(_ enable: Bool) -> Bool {
        enable ? self == .off : self == .enabled || self == .pending
    }
}

protocol OPDAudioIdleSystem: Sendable {
    func status() async -> OPDAudioIdleStatus
    func setRegistered(_ enable: Bool) async throws
}

// Keep ServiceManagement's synchronous calls off the UI thread. Nothing is
// registered, inspected or opened when OPD starts or a preview is constructed.
private actor OPDAudioIdleDaemon: OPDAudioIdleSystem {
    private lazy var daemon = SMAppService.daemon(plistName: "org.unixnu.opd-audio-idle.plist")

    func status() -> OPDAudioIdleStatus {
        switch daemon.status {
        case .notRegistered: return .off
        case .requiresApproval: return .pending
        case .enabled: return .enabled
        case .notFound: return .unavailable
        @unknown default: return .unavailable
        }
    }

    func setRegistered(_ enable: Bool) throws {
        if enable { try daemon.register() }
        else { try daemon.unregister() }
    }
}

@MainActor
final class OPDAudioIdleService: ObservableObject {
    @Published private(set) var status: OPDAudioIdleStatus?
    @Published private(set) var busy = false
    @Published private(set) var issue: String?
    private var refreshRequested = false
    private let system: any OPDAudioIdleSystem
    private let release: @MainActor () -> Void
    private let openSettings: @MainActor () -> Void

    init(system: any OPDAudioIdleSystem,
         release: @escaping @MainActor () -> Void,
         openSettings: @escaping @MainActor () -> Void) {
        self.system = system
        self.release = release
        self.openSettings = openSettings
    }

    convenience init() {
        self.init(system: OPDAudioIdleDaemon(),
                  release: { OPDAudioIdleService.requestRelease() },
                  openSettings: { SMAppService.openSystemSettingsLoginItems() })
    }

    // This one-way hint can only shorten a hold. It carries no state and
    // never queries or starts the daemon on the keyboard's audio queue.
    nonisolated static func requestRelease() {
        _ = notify_post("org.unixnu.opd-audio-idle.release")
    }

    func openLoginItems() {
        guard !busy, status == .pending else { return }
        openSettings()
    }

    @discardableResult
    func refresh() -> Task<Void, Never>? {
        guard !busy else { refreshRequested = true; return nil }
        return perform(nil)
    }

    // Called only by the user's switch or withdrawal button. The operation
    // belongs to this model, so closing the window cannot orphan the result.
    @discardableResult
    func setEnabled(_ enable: Bool) -> Task<Void, Never>? {
        guard !busy, status?.accepts(enable) == true else { return nil }
        if !enable { release() }
        return perform(enable)
    }

    private func perform(_ enable: Bool?) -> Task<Void, Never> {
        busy = true
        issue = nil
        return Task { @MainActor [self] in
            defer { busy = false }
            var cancelled = false
            // System Settings may already have changed the registration.
            if let enable, await system.status().accepts(enable) {
                do {
                    try Task.checkCancellation()
                    try await system.setRegistered(enable)
                } catch is CancellationError {
                    cancelled = true
                } catch {
                    let failure = error as NSError
                    cancelled = failure.domain == NSCocoaErrorDomain && failure.code == NSUserCancelledError
                        || failure.domain == NSOSStatusErrorDomain && failure.code == -60006 // errAuthorizationCanceled
                        || Task.isCancelled
                }
            }
            // Even a failed registration may now require approval. A return
            // from Settings during a read invalidates that snapshot.
            var latest: OPDAudioIdleStatus
            repeat {
                refreshRequested = false
                latest = await system.status()
            } while refreshRequested
            if latest != status { status = latest }
            guard let enable, latest.accepts(enable) else { return }
            if cancelled { issue = "操作已取消。" }
            else { issue = enable ? "系统未能注册后台服务，请重试。" : "系统未能移除后台服务，请重试。" }
        }
    }
}
