import AppKit
import SwiftUI

/// Shared artwork is normalized by tools/GenerateProviderIcons.swift.
@MainActor
enum ProviderArtwork {
    static var folder = Bundle.main.resourceURL?.appendingPathComponent("providers")
    private static var images: [String: NSImage] = [:]

    static func icon(_ provider: String) -> NSImage? {
        if let image = images[provider] { return image }
        guard let url = folder?.appendingPathComponent("\(provider).png"),
              let image = NSImage(contentsOf: url) else { return nil }
        images[provider] = image
        return image
    }

    /// One template image keeps both provider icons in the status item.
    /// macOS renders it in the correct foreground color for the menu bar.
    static func menuImage(_ groups: [ProviderLimits]) -> NSImage {
        let font = NSFont.monospacedDigitSystemFont(ofSize: 12, weight: .regular)
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: NSColor.black]
        let parts = groups.map { group -> (NSImage?, NSString, NSSize) in
            let image = icon(group.provider)
            let prefix = image == nil ? "\(group.name) " : ""
            let text = "\(prefix)\(group.peak)%\(group.trustworthy ? "" : "~")" as NSString
            return (image, text, text.size(withAttributes: attrs))
        }
        let width = parts.reduce(CGFloat(0)) { $0 + ($1.0 == nil ? 0 : 18) + ceil($1.2.width) }
            + CGFloat(max(0, parts.count-1)) * 10
        let image = NSImage(size: NSSize(width: width, height: 20), flipped: false) { rect in
            var x: CGFloat = 0
            for (icon, text, size) in parts {
                if let icon {
                    icon.draw(in: NSRect(x: x, y: 3, width: 14, height: 14))
                    x += 18
                }
                text.draw(at: NSPoint(x: x, y: (rect.height-size.height)/2), withAttributes: attrs)
                x += ceil(size.width) + 10
            }
            return true
        }
        image.isTemplate = true
        return image
    }
}

struct ProviderBadge: View {
    let provider: String

    var body: some View {
        if let icon = ProviderArtwork.icon(provider) {
            Circle()
                .fill(Palette.provider(provider))
                .overlay {
                    Image(nsImage: icon)
                        .renderingMode(.template)
                        .resizable()
                        .scaledToFit()
                        .foregroundStyle(Color(red: 20/255, green: 24/255, blue: 28/255))
                        .padding(12)
                }
                .overlay { Circle().strokeBorder(.black.opacity(0.35), lineWidth: 1) }
                .frame(width: 56, height: 56)
                .accessibilityLabel(provider == "codex" ? "Codex" : "Claude")
                .allowsHitTesting(false)
        }
    }
}

struct MenuBarUsage: View {
    @ObservedObject var bridge: Bridge

    var body: some View {
        Group {
            if bridge.state.alive, let groups = bridge.data?.providers,
               !groups.filter({ $0.peak >= 0 }).isEmpty {
                Image(nsImage: ProviderArtwork.menuImage(groups.filter { $0.peak >= 0 }))
                    .accessibilityLabel(bridge.barLabel)
            } else {
                Text(bridge.barLabel)
            }
        }
        .help(bridge.barLabel)
    }
}
