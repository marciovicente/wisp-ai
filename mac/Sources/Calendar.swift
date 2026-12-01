import EventKit
import Foundation

/// Publishes the next meeting to the bridge, for the board's calendar card.
///
/// Read HERE, through EventKit, and not in the bridge: Calendar access belongs
/// to an app that declares why it wants it (Info.plist), and the bridge is a
/// Python process. Same arrangement as the limits — the app holds the access,
/// the bridge only receives the result.
///
/// Started only once the bridge reports a single-screen board polling for it
/// (`board_dash`). Everyone without that board never sees the permission
/// prompt for a feature they cannot use.
@MainActor
final class CalendarFeed {
    static let shared = CalendarFeed()

    private let store = EKEventStore()
    private var timer: Timer?
    private var started = false

    func start() {
        guard !started else { return }
        started = true
        switch EKEventStore.authorizationStatus(for: .event) {
        case .fullAccess:
            begin()
        case .notDetermined:
            store.requestFullAccessToEvents { granted, _ in
                Task { @MainActor in
                    if granted { CalendarFeed.shared.begin() } else { CalendarFeed.shared.begin(denied: true) }
                }
            }
        default:
            begin(denied: true)
        }
    }

    /// Every minute: the board counts down in minutes, and the bridge treats
    /// 15 minutes of silence as "the app is not sending" — so a dead app
    /// cannot leave a stale meeting behind.
    ///
    /// Without access it still publishes, saying so: the card then reads
    /// "calendar locked" instead of claiming a free day it cannot see.
    private func begin(denied: Bool = false) {
        if !denied {
            NotificationCenter.default.addObserver(forName: .EKEventStoreChanged, object: store,
                                                   queue: .main) { _ in
                Task { @MainActor in CalendarFeed.shared.publish() }
            }
        }
        timer = Timer.scheduledTimer(withTimeInterval: 60, repeats: true) { _ in
            Task { @MainActor in CalendarFeed.shared.publish(denied: denied) }
        }
        publish(denied: denied)
    }

    /// The next timed event that has not ended, within the next 24 hours —
    /// tomorrow morning's first meeting is worth seeing the night before.
    /// All-day entries are skipped ("Holiday" is nothing to count down to), and
    /// so are cancelled ones and invitations you declined.
    private func publish(denied: Bool = false) {
        if denied {
            send(["err": "access"])
            return
        }
        let now = Date()
        let window = store.predicateForEvents(withStart: now.addingTimeInterval(-6 * 3600),
                                              end: now.addingTimeInterval(24 * 3600),
                                              calendars: nil)
        let next = store.events(matching: window)
            .filter { e in
                !e.isAllDay && e.endDate > now && e.status != .canceled
                    && e.attendees?.first(where: { $0.isCurrentUser })?.participantStatus != .declined
            }
            .min { $0.startDate < $1.startDate }

        var body: [String: Any] = [:]
        if let e = next {
            body = ["t": e.title ?? "", "start": e.startDate.timeIntervalSince1970,
                    "end": e.endDate.timeIntervalSince1970]
        }
        send(body)
    }

    private func send(_ body: [String: Any]) {
        guard let data = try? JSONSerialization.data(withJSONObject: body) else { return }
        let url = URL(string: "http://127.0.0.1:\(Bridge.port)/calendar")!
        Task.detached { await CalendarFeed.post(data, to: url) }
    }

    private nonisolated static func post(_ data: Data, to url: URL) async {
        var req = URLRequest(url: url)
        req.httpMethod = "POST"
        req.timeoutInterval = 5
        req.setValue("application/json", forHTTPHeaderField: "Content-Type")
        req.httpBody = data
        _ = try? await URLSession.shared.data(for: req)
    }
}
