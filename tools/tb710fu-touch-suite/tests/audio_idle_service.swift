// SPDX-License-Identifier: BSD-2-Clause-Patent
// No ServiceManagement registration, notification posts, settings UI or HAL.
import Foundation

@MainActor
private final class IdleSystemFixture: OPDAudioIdleSystem {
    var actual: OPDAudioIdleStatus = .off
    var reads = 0
    var changes: [Bool] = []
    var nextRead: (() -> Void)?
    var change: ((Bool) throws -> Void)?

    func status() async -> OPDAudioIdleStatus {
        reads += 1
        let snapshot = actual
        let action = nextRead
        nextRead = nil
        action?()
        return snapshot
    }

    func setRegistered(_ enable: Bool) async throws {
        changes.append(enable)
        if let change { try change(enable) }
        else { actual = enable ? .enabled : .off }
    }
}

@main
struct AudioIdleServiceTest {
    @MainActor static func main() async {
        let system = IdleSystemFixture()
        var releases = 0, opens = 0
        let service = OPDAudioIdleService(system: system, release: { releases += 1 },
                                           openSettings: { opens += 1 })
        precondition(system.reads == 0 && service.status == nil && !service.busy)
        precondition(service.setEnabled(true) == nil)
        service.openLoginItems()
        await service.refresh()?.value
        precondition(service.status == .off && system.changes.isEmpty && opens == 0)

        // A returned error can still leave an approval request in Settings.
        system.change = { enable in
            precondition(enable && service.busy && service.setEnabled(false) == nil)
            system.actual = .pending
            throw CocoaError(.fileWriteNoPermission)
        }
        let enabling = service.setEnabled(true)!
        precondition(service.busy && service.setEnabled(true) == nil)
        await enabling.value
        precondition(service.status == .pending && !service.busy && service.issue == nil)
        precondition(system.changes == [true] && service.setEnabled(true) == nil)
        service.openLoginItems()
        precondition(opens == 1 && releases == 0)
        system.change = { enable in
            precondition(!enable && releases == 1, "release must precede unregister")
            system.actual = .off
        }
        await service.setEnabled(false)?.value
        precondition(system.changes == [true, false] && service.status == .off)

        // Approval arrived as the app came forward during an older read.
        let before = system.reads
        system.actual = .pending
        system.nextRead = {
            system.actual = .enabled
            precondition(service.refresh() == nil && service.refresh() == nil)
        }
        await service.refresh()?.value
        precondition(system.reads == before + 2 && service.status == .enabled)
        precondition(system.changes == [true, false] && service.setEnabled(true) == nil)
        service.openLoginItems()
        precondition(opens == 1)

        system.change = { _ in throw CancellationError() }
        await service.setEnabled(false)?.value
        precondition(service.status == .enabled && !service.busy && service.issue == "操作已取消。")
        system.change = { _ in throw CocoaError(.fileWriteNoPermission) }
        await service.setEnabled(false)?.value
        precondition(service.status == .enabled && service.issue != nil && releases == 3)
        system.change = nil
        await service.setEnabled(false)?.value
        precondition(service.status == .off && service.issue == nil && releases == 4)

        // An external change between rendering and clicking must not cause a
        // second registration. Returning to this page never opts in either.
        let count = system.changes.count
        system.actual = .enabled
        await service.setEnabled(true)?.value
        precondition(service.status == .enabled && system.changes.count == count)
        system.actual = .unavailable
        await service.refresh()?.value
        precondition(service.status == .unavailable && service.setEnabled(true) == nil)
        precondition(service.setEnabled(false) == nil && releases == 4)
        system.actual = .off
        await service.refresh()?.value
        precondition(service.status == .off && system.changes.count == count)
        await service.setEnabled(true)?.value
        precondition(service.status == .enabled && !service.busy && system.changes.count == count + 1)
        print("PASS audio idle service: opt-in, pending, withdrawal, release, cancellation, failure and foreground races")
    }
}
