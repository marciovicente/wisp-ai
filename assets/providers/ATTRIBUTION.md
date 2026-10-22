# Provider artwork

These marks identify the services whose subscription limits Wisp displays.
They belong to their respective owners; they are not Wisp branding.

- **Claude:** the monochrome tray mark distributed with the official Claude
  desktop app (`Contents/Resources/TrayIconTemplate@3x.png`).
  [Claude desktop](https://claude.ai/download).
- **Codex:** represented by OpenAI's monochrome Blossom mark, from
  [OpenAI's official logo package](https://cdn.openai.com/brand/OpenAI-Logos-2025.zip),
  `OpenAI-black-monoblossom.png` and its SVG counterpart.
  [OpenAI design guidelines](https://openai.com/brand/).

Run `swift tools/GenerateProviderIcons.swift` from the repository root to
normalize transparent margins for the Mac resources and generate the provider
4-bit glyphs at 18 pixels (limit tags) and 36 pixels (mascot badges) in `firmware/main/provider_icons.h`. The firmware glyphs
live in flash and reuse the existing labels; no asset-partition update or
additional image widgets are needed.
