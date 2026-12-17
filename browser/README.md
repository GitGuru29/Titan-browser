# Titan Browser (C++20 / WebKitGTK + Lethe Metasearch)

High-performance, low-RAM native Linux web browser built in pure **C++20** with **WebKitGTK (`webkit2gtk-4.1`)** and deeply integrated with the **Lethe** privacy-first metasearch engine.

## Why WebKitGTK + C++20?
- **Low RAM Footprint:** Less than half the memory usage of Chromium/Electron, with hard per-WebProcess memory pressure caps (`WebKitMemoryPressureSettings`) and automatic background **Tab Sleeping** (`webkit_web_view_terminate_web_process`).
- **Native Compiled Adblock (Titan Shield):** Compiles Lethe's `lethe-adblock` EasyList/ABP rules (plus optional `~/.config/titan-browser/adblock.txt`) into WebKit's native C++ DFA bytecode filter (`WebKitUserContentFilterStore`) alongside Intelligent Tracking Prevention (ITP) and URL tracker stripping (`utm_*`, `fbclid`, `gclid`).
- **Auto-Managed Lethe Sidecar:** Probes `http://127.0.0.1:8080/healthz` asynchronously, auto-spawns `lethe` when installed, and gracefully falls back to DuckDuckGo if offline.

## Chrome-Style Features
- **Chrome-style Tab Strip:** Curved tabs, colored **Tab Groups** (collapsible pills), **Pinned Tabs**, inline **Audio Mute**, **Tab Search (`Ctrl+Shift+A`)**, **Reopen Closed Tab (`Ctrl+Shift+T`)**, and **Tab Sleeping**.
- **Smart Omnibox:** URL/Lethe search resolution, live SQLite Bookmarks & History autocomplete, TLS connection info popover, Zoom pill, and Bookmark star (`Ctrl+D`).
- **Chrome Productivity:** Bookmarks Bar (`Ctrl+Shift+B`), Collapsible Side Panel (Bookmarks, History, Downloads, RAM Saver), Floating Find-in-Page (`Ctrl+F`), Downloads Manager (`Ctrl+J`), Print/PDF (`Ctrl+P`), Web Inspector/DevTools (`F12`), True Ephemeral Incognito (`Ctrl+Shift+N`), Session Restore, and ArchTitan Spatial Glass dark/light live theme sync.
- **Internal Pages:** `titan://newtab`, `titan://history`, `titan://bookmarks`, `titan://downloads`, `titan://lethe`, `titan://settings`.

## Build
```bash
cmake -S browser -B browser/build -DCMAKE_BUILD_TYPE=Release
cmake --build browser/build -j$(nproc)
./browser/build/titan-browser
```

