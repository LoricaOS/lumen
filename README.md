# lumen

**lumen** is the compositor and display server for [LoricaOS](https://github.com/LoricaOS),
a capability-based, no-ambient-authority x86-64 operating system built on the
from-scratch [Aegis](https://github.com/LoricaOS/Aegis) kernel.

lumen owns the screen. It maps the framebuffer, draws the desktop, and is the
single process every graphical application talks to in order to get a window.
A GUI app does not touch the framebuffer or the input devices itself — it
connects to lumen over an `AF_UNIX` socket, asks for a window, and receives a
shared-memory buffer it draws into plus a stream of input events. lumen
composites every client's surface, its own built-in surfaces (Welcome, system
information, quick terminal, error viewer and search), and the cursor into the
framebuffer. The top bar and menus are `lumen-shell`; the dock is `citadel-dock`.

![Afterglow development desktop: Welcome in an x86-64 QEMU session](docs/afterglow.jpg)

Press **Alt+Space** or right-click the desktop to search apps, settings,
windows and files in your home folder. Type an expression such as
`12*(4+3)` and press Enter on its result to copy the answer.
**Alt+B** opens Projects and the opt-in session restore setting.
**Alt+J** shows four desks. Select one with 1–4, press R to name it,
M to send the focused window there, or Enter to switch.
**Alt+4** through **Alt+7** tile corners, **Alt+8** and **Alt+9**
adjust the split, and **Alt+H** pairs a floating window with a tile.
**Alt+S** or Print Screen opens the capture toolbar. Use W for a window,
R for a region, M to mark, Enter to save, or C to save and copy the PNG.
**Alt+V** opens session clipboard history. Ctrl+P pins an entry.
Select **Windows** or press **Ctrl+W** inside search to see previews.
**Alt+backtick** opens that view directly and selects the next window.
Type to filter, move with the arrows or Tab, use Home or End to jump to
the first or last result, then press Enter to switch, restore or launch.
Escape leaves focus where it was. **Alt+N** and **Alt+P** switch directly
between visible windows in creation order.

**Alt+Tab** holds a recent-window preview on a matching Aegis kernel.
Keep Alt held and tap Tab again, or Shift+Tab to go back. Release Alt
to switch, or press Escape to cancel. **Alt+D** shows the desktop.
Press it again to bring back just the windows hidden by that action.

**Ctrl+Shift+P** opens the focused app's command palette. Type part of
a menu title or action label, use the arrows or Tab and press Enter.
Escape cancels. If the window or its menu changes, reopen the palette.

**Alt+G** moves a window and **Alt+R** resizes it. Use the arrows to
adjust the outline. **Space** toggles one-pixel steps and **Tab** switches
between moving and resizing without losing the preview. **Enter** applies
it; **Esc** or a click cancels it. Fixed-size windows can still move, and
**Alt+0** brings a misplaced window back to the center. These shortcuts
leave Quick Terminal's input alone.

Drag a resizable window by its bottom-right grip to preview a new size.
Drag its title to the left or right edge to tile, or to the top to
maximize. Double-clicking the title toggles maximize. **Alt+1** and
**Alt+2** tile, **Alt+3** toggles maximize, **Alt+0** restores the
floating frame or centers it, and **Alt+M** minimizes the focused
window. **Ctrl+Alt+T** toggles the quick terminal.

**Alt+/** opens the system menu. Left and Right switch menus, Up and
Down select actions, and Enter activates. Esc dismisses the menu without
closing the document underneath it.

**Alt+W** asks one window to close. **Alt+Q** asks the focused app
instance to quit, not every copy of that app. If a document needs review,
resolve it first, then request Quit again. If an eligible app has not
replied after five seconds, Lumen offers **Force Quit** with **Cancel**
selected. Escape cancels. This is separate from **Ctrl+Alt+Q** (sign out).
See [targeting and limits](docs/ARCHITECTURE.md#window-close-and-app-quit).

This repository is a **standalone LoricaOS component**. It does not vendor the
GUI toolkit; it fetches a pinned build artifact of the
[glyph](https://github.com/LoricaOS/glyph) toolkit (`GLYPH_VERSION`), compiles
against it, and packs a signed [herald](https://github.com/LoricaOS) system
package, `lumen.hpkg`.

---

## Where lumen fits

LoricaOS is decomposed into independent repositories:

| Repo | Role |
|------|------|
| `LoricaOS/Aegis` | The kernel. Provides the framebuffer mapping, PTYs, `AF_UNIX` sockets, `memfd`, the capability model, and the syscalls lumen uses. |
| `LoricaOS/LoricaOS` | The OS: userland, rootfs, ISO/installer. Assembles the components into a bootable system. |
| `LoricaOS/glyph` | The GUI toolkit. Provides window/surface primitives, the software renderer (`draw_*`, `font_*`), the terminal emulator core (`glyph_term`), theme/preferences, the `/apps` bundle registry, **and the client side of lumen's window protocol** (`lumen_proto.h`, `lumen_client.h`). |
| `LoricaOS/lumen` | **This repo.** The compositor/display server. The foundational graphical component. |

Everything graphical depends on lumen. The desktop session manager (Bastion)
launches lumen; the dock, application launcher, file manager, editor,
calculator, settings, the standalone terminal, and the GUI installer are all
lumen clients that connect to `/run/lumen.sock`. In herald packaging terms,
those components declare `depends=lumen`.

Because lumen ships the desktop fonts (Lorica Sans and Lorica Mono) and logo
assets inside its package, every component that depends on lumen gets the fonts
transitively — there is no separate font package to install.

---

## Architecture overview

lumen is a single-threaded, poll-driven compositor. `main()`
(`src/main.c`) maps the framebuffer, sets up the compositor, opens the input
devices and the client socket, then runs one event loop:
service clients, read keyboard and mouse, read terminal PTYs, check preferences,
composite the dirty regions, present.

The source is organized into focused modules:

| File | Responsibility |
|------|----------------|
| `src/main.c` | Framebuffer mapping, input, runtime preferences, client process spawning and reaping. |
| `src/compositor.c` / `.h` | Window stack, focus, placement, input capture, snap and drag-and-drop. |
| `src/scene.c` | Damage, wallpaper scaling, glass, shadows, frame controls, overlays and presentation. |
| `src/switcher.c` | Search of open and minimized windows plus registered `/apps` bundles. |
| `src/lumen_server.c` / `.h` | The `AF_UNIX` window-protocol server: accept/handshake, per-client state, `CREATE_WINDOW`/`CREATE_PANEL`/`DAMAGE`/`DESTROY`/`INVOKE`/`DRAG_START`/`SET_ADMIN`, the `memfd` shared-buffer handoff via `SCM_RIGHTS`, and input/focus/DnD event delivery back to clients. |
| `src/menu.c` / `.h` | Validate v2 app menus, send the focused menu to each panel and route commands back to the app. |
| Glyph `glyph_cursor` | Save-under software cursor, shared with Bastion. |
| `src/terminal.c` / `.h` | The quick terminal, using Glyph's terminal emulator and a PTY. Regular terminals are separate clients. |
| `src/about.c` / `.h` | Welcome, live-session actions, early-release notice, and system information. |

### The compositor model

The compositor keeps a Z-ordered array of up to `MAX_WINDOWS` (16) windows
(`compositor_t.windows`, top of stack is last). Each window is a glyph
`glyph_window_t`. Windows come in two flavours:

- **In-process windows** owned by lumen itself: the dropdown terminal, error
  viewer and Welcome/About window. lumen renders their content directly.
- **Proxy windows** owned by external clients. The client renders into a shared
  `memfd` buffer; the compositor reads that buffer when it composites. A
  `proxy_window_t` (`src/lumen_server.c`) ties the glyph window to the client
  connection and the shared mapping.

Rendering is **damage-driven**. Event handlers accumulate dirty rectangles
(`comp_add_dirty`), and `comp_composite` repaints only those regions — redrawing
the desktop under the overlapping window stack and copying just the affected
regions to the framebuffer (`present`).
`full_redraw` invalidates the glass caches on stack, theme or wallpaper
changes. Overlay repaints can reuse the windows' blurred backdrops. See
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for the full compositing pipeline,
including full-window glass, legacy clients and rounded-corner handling.

The development desktop needs matching Aegis login scopes, Vigil,
Bastion, Glyph and stsh. Lumen
tracks its own launches through first paint and wait, independently of
titles and window closure. App failures stay in this desktop's memory;
Esc dismisses and Ctrl+L clears them without clearing Vigil history.
See [session ownership](docs/ARCHITECTURE.md#graphical-session-ownership)
for the private pipe protocol, logout deadline and child-wait limits.

### Client connection and the window protocol

lumen listens on `/run/lumen.sock` (`AF_UNIX`, `SOCK_STREAM`). The wire protocol
is defined in the glyph toolkit (`lumen_proto.h` / `lumen_client.h`), so clients
and the server share one definition. The exchange is:

1. **Handshake.** On connect the client sends a `lumen_hello_t` (`magic` +
   `version`); the server validates it against `LUMEN_MAGIC` / `LUMEN_VERSION`
   and replies with a `lumen_hello_reply_t` status.
2. **Create a window.** The client sends `LUMEN_OP_CREATE_WINDOW` (or
   `LUMEN_OP_CREATE_PANEL`). The server allocates a `memfd`, `ftruncate`s it to
   `width*height*4`, maps it, and replies with a `lumen_window_created_t`
   carrying the geometry — and the `memfd` itself passed as an `SCM_RIGHTS`
   ancillary message. The client maps the same `memfd` and draws into it.
3. **Damage.** When the client has drawn a frame it sends `LUMEN_OP_DAMAGE`; the
   compositor marks the window dirty and presents it. The first `DAMAGE` is also
   what reveals the window (it is created unpresented so its uninitialized
   buffer never flashes) and triggers its open animation.
4. **Events.** The compositor delivers `LUMEN_EV_KEY`, `LUMEN_EV_MOUSE`
   (down/up/move/wheel), `LUMEN_EV_FOCUS`, the drag-and-drop events
   (`LUMEN_EV_DRAG_OVER` / `_LEAVE` / `LUMEN_EV_DROP`), and `LUMEN_EV_CLOSE_REQUEST`
   back over the same socket.

Two additional opcodes are notable. `LUMEN_OP_INVOKE` lets a client (the dock)
ask the compositor to launch a named application — resolved through glyph's
`/apps` bundle registry and spawned as a new client process. `LUMEN_OP_SET_ADMIN`
lets a client flag a window as an elevated/admin session, which the compositor
renders with an unmistakable red titlebar tint.

The server is hardened against malformed clients: every fixed-size opcode
requires the client-declared header length to match the expected struct size
exactly, and the connection is dropped on any mismatch rather than guessing
(`lumen_server_read`). Client and per-client window counts are bounded
(`LUMEN_MAX_CLIENTS` = 8, `LUMEN_MAX_WINDOWS_PER_CLIENT` = 8).

### Input and the cursor

lumen reads the raw keyboard from `stdin` (put into raw, non-canonical mode) and
the mouse from `/dev/mouse` (non-blocking). Mouse events are batched per frame —
adjacent deltas are coalesced without discarding button transitions — to keep the
pointer responsive. Keyboard handling decodes escape sequences inline (bare ESC,
CSI arrow keys, and the compositor's global chords) and otherwise forwards keys
to the focused window's `on_key` callback or to its PTY.

The cursor (`glyph_cursor`) is drawn in software with **save-under**: before the
sprite is blitted, the framebuffer pixels beneath it are copied aside, so
`glyph_cursor_hide()` can restore them without a recomposite. Pure pointer motion (no
content change) takes a fast path that only hides and re-shows the cursor.

### The built-in dropdown terminal

A single quake-style dropdown terminal lives in-process (`src/terminal.c`).
The first Ctrl+Alt+T creates it; subsequent presses hide or show the
same session. It is a thin wrapper over glyph's shared
`glyph_term` emulator core plus a PTY opened by glyph's
`glyph_pty_open_and_spawn`. The main loop polls every window that carries a PTY
(`win->tag` ≥ 0) and feeds output into the emulator. Regular terminal windows
are a separate standalone client (`/bin/terminal`); only the dropdown remains
embedded in the compositor.

### Framebuffer handling

lumen maps the linear framebuffer once via `sys_fb_map` (syscall 513), which
returns its address, dimensions, pitch, and bpp. It composites into a
heap-allocated **backbuffer** and flips finished regions to the real framebuffer,
so clients never see partial frames. A `sys_present` syscall (515) is issued
after each flip (a no-op on a direct framebuffer, a hook for buffered display
paths). Night Light, when enabled, is applied as a warm tint during the flip.

---

## The capability model

LoricaOS has **no ambient authority**. A process can do nothing to the system
except through capabilities granted to it by kernel policy at exec time; there is
no implicit "root can do anything". lumen's capability set is declared in
`pkg/caps.d/lumen` and installed to `/etc/aegis/caps.d/lumen`:

```
service FB THREAD_CREATE PROC_READ POWER
```

| Capability | Why lumen needs it |
|------------|--------------------|
| `FB` | Direct framebuffer access. lumen maps the linear framebuffer with `sys_fb_map` and writes pixels to it — it *is* the display server, so this is its defining capability. |
| `THREAD_CREATE` | Spawn apps from search, Welcome or `LUMEN_OP_INVOKE`. |
| `PROC_READ` | Check client identity. Its write right lets Lumen signal init or a verified direct child after local confirmation. |
| `POWER` | Signal init (PID 1) after local restart or power-off confirmation. A failed signal leaves the desktop usable; there is no raw reset fallback. |

`service` marks an explicit executable policy, not administrator authorization.
Bastion, not Lumen, holds `IPC_BIND`. It supplies a fresh bound display socket
for every login. Lumen listens as the signed-in account.

---

## Building

lumen builds with a musl cross-compiler against the prebuilt glyph toolkit.

Requirements:

- `MUSL_CC` — a musl `gcc` (defaults to `musl-gcc` on `PATH`). LoricaOS userland
  is built against musl.
- Python 3 with its standard `zlib` module for packaging the wallpaper.
- `HERALD_KEY` — optional package signing key (ECDSA P-256 private key).
  Local builds without it produce an unsigned package.
- Network access (or a pre-populated cache) to fetch the glyph toolkit artifact.

```sh
make                       # fetch toolkit + build lumen.elf + pack lumen.hpkg
HERALD_KEY=/path/to/key make
MUSL_CC=/opt/musl/bin/musl-gcc make
make clean                 # remove build outputs + the fetched toolkit
```

The v2 branch uses development Glyph (`controls.h`, `draw_cover` and
`glyph_app_matches`) and matching Bastion and Vigil with the private display
handoff and `greeter` policy.
Until Glyph 2.0.0 is published, stage the local SDK in
a fresh `toolkit/` for preview builds and use that same **source checkout**
for native tests:

```sh
make test GLYPH_SRC=../glyph
make test GLYPH_SRC=../glyph BENCH_FONT=assets/LoricaSans-Regular.ttf
sh tools/bench-paint.sh . ../glyph
```

`BENCH_FONT` measures composition from retained surfaces. For a comparison
across revisions, run **this checkout's** `tools/bench-paint.sh` against
each Lumen/Glyph source pair. It accepts 1.3.1/1.2.3, Afterglow and Stride.
The same driver includes a client present copy, the corresponding server
copy or changed-row scan, and the compositor's writes into a RAM display.
It checks the changed pixels and drag geometry. Neither test measures IPC,
app rendering or the hardware video bus. For guest input-to-pixel times
see `tools/bench-desktop.py` in LoricaOS. See the
[session contract](docs/ARCHITECTURE.md#graphical-session-ownership) for
lock, unlock, sign-out and panel dismissal behavior.

For a full desktop, rebuild `lumen-shell` with the same Glyph version.
The build checks `toolkit/VERSION` before linking; a switch between
different versions doesn't require a clean. When testing a development
archive under an existing version, use a fresh build directory.
Test the resulting live ISO from the LoricaOS tree:
`python3 tools/test-desktop.py path/to/desktop.iso --launcher --windows`,
`python3 tools/test-afterglow.py path/to/desktop.iso` and
`python3 tools/test-workspace.py path/to/desktop.iso`. Include a
rebuilt `lumen-dbg` in `make desktop-probe CANDIDATE_PACKAGES=build/review`
to test replacing a focused app's menu and invoking a second-column action.
The released shell 1.0.1 uses a different fixed-size app menu layout.
See [integration and verification](docs/ARCHITECTURE.md#integration-and-verification).

The build (`Makefile`) does three things:

1. **Fetch the toolkit.** `tools/fetch-glyph.sh $(GLYPH_VERSION) toolkit`
   downloads `glyph-<ver>.tar.gz` from the glyph repo's releases (or uses the
   cached copy under `vendor/`) and unpacks its `include/` and `lib/` into
   `toolkit/`. This mirrors how LoricaOS fetches the kernel artifact.
2. **Compile.** `$(MUSL_CC)` builds the `src/*.c` sources against
   `toolkit/include` and links `toolkit/lib`'s `-lcitadel -lglyph` into
   `lumen.elf`. The version string is injected via `-DAEGIS_VERSION`.
3. **Pack.** `tools/pack.sh` stages the payload, builds `lumen.hpkg`, and signs
   it.

The pinned toolkit version lives in `GLYPH_VERSION`; lumen's own version lives in
`VERSION`.

---

## Packaging

`lumen.hpkg` is a **herald system package**: a manifest-first, uncompressed POSIX
`ustar` archive accompanied by a detached `lumen.hpkg.sig` ECDSA-P256/SHA-256
signature (`tools/pack.sh`). Because lumen is `class=system` (it holds the
`POWER` capability), herald installs its whole payload tree verbatim:

```
manifest                          id, name, version, class=system
bin/lumen                         the compositor (stripped)
etc/aegis/caps.d/lumen            its capability policy
usr/share/fonts/LoricaSans-Regular.ttf
usr/share/fonts/LoricaMono-Regular.ttf
usr/share/logo.raw                LoricaOS wordmark for Bastion and Setup
usr/share/icons/lorica/LoricaOS.png  system menu, notifications and Welcome
usr/share/wallpaper.png           Afterglow, dark
usr/share/dawn.png                Afterglow, light
usr/share/ridge.png               original desktop landscape
```

The fonts ship here so that every component depending on lumen inherits them.
Rebuild the clients with the matching Glyph SDK when changing the font paths:
Glyph is statically linked, and the package does not install compatibility aliases.
LoricaOS supplies fallback bundle icons at image assembly. Glyph uses those
same icons in Welcome, search, the applications grid and the dock.

The two 1280×800 Afterglow PNGs are checked-in artwork. Regenerate them
with `python3 tools/render-afterglow.py` (NumPy and Pillow), not as part
of the package build. `tools/pack-wallpaper.py` still encodes the original
`assets/wallpaper.raw` losslessly for **Ridge**. Rebuild Bastion, Setup
and Settings against matching Glyph sources so they use the same prints.
The [earlier desktop](docs/desktop.jpg) is a comparison, not a v2 capture.

The [LoricaOS artwork](assets/logo.svg) uses original outlined lettering,
not an installed font. The SVG is the light-background master. The reverse
PNG and raw exports use white lettering, a lavender ridge and a warm sun
for the dark wallpaper. To regenerate them, install `resvg-py==0.2.6`
and `Pillow==12.2.0` in a Python environment and run:

```sh
python3 tools/render-logo.py
python3 tools/render-logo.py --check
```

The build uses the checked-in exports. Copy `assets/LoricaOS.png` to
`rootfs-desktop/apps/LoricaOS/icon.png` in the OS image sources when
updating the fallback for older packages. The black corners in the tile
are Glyph's transparency key. Do not use the tile as the wordmark.

Install it directly:

```sh
herald install lumen
```

or pull it in as part of the `desktop` meta-package. lumen is the base of the
graphical stack — everything else in the desktop declares `depends=lumen`.

---

## Repository layout

```
.
├── Makefile               fetch toolkit → build lumen.elf → pack lumen.hpkg
├── VERSION                lumen's version
├── GLYPH_VERSION          pinned glyph toolkit artifact version
├── src/
│   ├── main.c             entry point + event loop + shortcuts
│   ├── compositor.c/.h    window management and input
│   ├── scene.c            shared scene painter
│   ├── switcher.c/.h      window and application search
│   ├── screenshot.c       PrintScreen capture and preview
│   ├── error_viewer.c/.h  desktop diagnostics
│   ├── lumen_server.c/.h  AF_UNIX window-protocol server
│   ├── terminal.c/.h      in-process dropdown terminal (glyph_term wrapper)
│   └── about.c/.h         Welcome and About LoricaOS
├── tests/desktop.c        headless compositor tests
├── pkg/
│   └── caps.d/lumen       capability policy (installed to /etc/aegis/caps.d)
├── assets/
│   ├── LoricaSans-Regular.ttf     desktop UI font
│   ├── LoricaMono-Regular.ttf     monospace/terminal font
│   ├── logo.svg                   master emblem and lettering
│   ├── logo.png                   reverse wordmark, transparent background
│   ├── logo.raw                   width/height header + BGRA, little-endian
│   ├── LoricaOS.png               black-keyed system badge
│   ├── afterglow.png, dawn.png    dark and light prints
│   └── wallpaper.raw              original Ridge pixels
├── tools/
│   ├── fetch-glyph.sh     fetch + unpack the pinned glyph toolkit artifact
│   ├── render-afterglow.py  offline wallpaper artwork
│   ├── pack-wallpaper.py  encode the native XRGB export as RGB PNG
│   └── pack.sh            build + sign lumen.hpkg
└── docs/
    └── ARCHITECTURE.md    compositor internals in depth
```

Build outputs (`lumen.elf`, `lumen.hpkg`, `lumen.hpkg.sig`), the fetched
`toolkit/`, and the `vendor/` cache are git-ignored.

---

## See also

- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) — the compositing pipeline,
  the protocol exchange, input/cursor handling, the dropdown terminal, and the
  About window, in detail.
- [`LoricaOS/glyph`](https://github.com/LoricaOS/glyph) — the toolkit lumen builds
  against and the home of the window protocol.
- [`LoricaOS/Aegis`](https://github.com/LoricaOS/Aegis) — the kernel.
