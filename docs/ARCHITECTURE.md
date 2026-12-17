# Lumen architecture

Lumen owns input, window placement, and presentation to the framebuffer.
Glyph owns drawing primitives, fonts, the theme, app discovery and the wire
format. Bastion owns session startup and locking. The shell, dock and app grid
are independent processes. No application needs to map the framebuffer.

## Startup and frame loop

`src/main.c` maps the framebuffer (513), creates a backbuffer with the same
pitch, initializes Glyph and the cursor, and listens on the bound socket
for `/run/lumen.sock` supplied by Bastion. With preset 0 it tries the
user's selected picture first (a regular image file), then Afterglow
(`wallpaper.png` or `dawn.png`, depending on the appearance). Preset 4
loads `ridge.png`. If a print is missing Lumen tries the remaining
`/usr/share/wallpaper.{png,jpg,jpeg,bmp,raw}` candidates.
The raw file is two little-endian 32-bit dimensions followed by packed XRGB
pixels. `comp_fit_wallpaper` scales to cover once, with a centered crop and
bilinear interpolation. A missing image falls back to the theme gradient.
Solid, Slate and Accent need no decoded picture. Settings and Lumen use
`glyph_theme_gradient` for their colors. Changing the picture, preset or
Afterglow appearance reloads and fits the image. A change to the accent, light
mode, glass, wallpaper or night light invalidates the backdrop. Solid mode
skips blur and releases the window's blur cache when the pane is painted.

The first composite replaces Bastion's last frame directly. `[LUMEN] ready`
means the listener started and the background is on screen, **not** that
every panel has connected. Listener failure exits before that marker.
The first quick-terminal shortcut creates the surface, PTY and shell.
Hiding the terminal preserves those resources for reuse. The system menu and notification center
open Welcome on demand. Welcome shows the early-release notice and
only offers installation when the installer bundle is available. About uses
the same window, including when it is minimized. The version comes from
`/etc/lorica-version`, not the compositor package version.

Each iteration reaps children, checks the failure log, polls all client
sockets together (handling disconnects in reverse slot order),
updates dock and shell state, processes input and PTY output, and presents
at most once. Motion is batched, but each button transition is dispatched in order.
`glyph_cursor_hide` and `glyph_cursor_show_from` restore and save cursor
pixels independently of the scene. Normally the save-under comes from
RAM, avoiding reads from video memory even while dragging. For night
light or a cursor overlapping a presentation-only guide, use the actual
displayed pixels. Pure motion does not need to repaint the scene.
During animation, the loop budgets 16 ms per frame including paint time.
It waits on input, PTY, listen and client descriptors for the time left,
so an input need not wait through an animation sleep. The idle 250 ms
poll cap allows periodic checks for theme changes and service failures.

## Stack and input

`src/compositor.c` keeps up to 16 `glyph_window_t` pointers in paint order.
The always-on-top group is a contiguous suffix. Hit testing walks backwards
and skips invisible and unpresented surfaces. Anchored panels never take
keyboard focus. Closing or minimizing the active window selects the topmost
remaining keyboard target, including a visible dropdown or launcher.
`focus` is responsible for focus flags, proxy notifications and dock updates.

`comp_place_window` centers apps inside the work area and offsets coincident
titlebars. `comp_snap_rect` determines both the preview and resize request.
The top reservation is Glyph's `TOPBAR_HEIGHT`; the bottom reservation is
currently fixed for Citadel's 80 px dock, 10 px inset and 6 px gap. Clients
opt into resizing. A drag must move more than three pixels; the initial
floating geometry survives tiling and maximizing. A new buffer arrives
asynchronously; the requested client area excludes the frame.

The same control layout drives hover, clicks and drawing. A title control
commits only on release over the same control on the same window. A resize
grip takes precedence over content and previews the new client dimensions
in the overlay. Only release requests a new buffer; a successful manual
resize replaces the previous floating-size history. Content captures
the mouse until release; a `DRAG_START` from the captured proxy transfers
ownership to Lumen. It draws the label and sends `DRAG_OVER`, `DRAG_LEAVE`
and `DROP` in client coordinates. Disconnect cancels any outstanding capture.

Keyboard adjustments use the same outline and size constraints as grip
resizing. Arrows move the whole frame or its bottom-right corner. Normal
steps are 16 logical pixels; fine steps are one framebuffer pixel. An
oversized legacy window can pan to reveal either edge. Moving a tile
previews its saved floating frame, leaving both the tile and its history
intact until Enter. The focus owns the preview: a change of focus, another
chord, a click, a modal overlay or lock cancels it. Typing while the outline
is visible never edits the document. Quick Terminal and chromeless clients
cannot start a frame adjustment or a direct cycle.

`src/switcher.c` uses the reverse stack plus `glyph_apps_scan`. Results
include minimized windows. Selecting one activates its global id, not a
client-local window number. App launches resolve bundle ids again through
`comp_invoke`, just like dock launches. The overlay consumes keyboard and
pointer input without taking focus from the underlying app. It rebuilds
results after stack changes before processing input. The window-only view
uses the same selection and includes previews of presented, framed windows.
`comp_draw_preview` samples four points per output pixel from the client
area of the last painted surface. It resolves glass against a neutral fill,
never the contents of the window underneath. No new protocol, retained
thumbnail store or screenshot files. Minimized windows can show an old
frame until restored. App icons inferred from titles are decorative;
activation uses the window ID and Quit still requires a verified launch.

| Input | Action |
| --- | --- |
| Alt+Space or desktop right-click | Search apps and windows |
| Alt+/ | Navigate the top bar without changing the focused document |
| Alt+backtick | Open Windows or advance the selection |
| Ctrl+W inside search | Switch between all results and Windows |
| Arrows, Tab, Home, End, wheel, Enter, Esc | Navigate, accept or cancel search |
| Alt+N / Alt+P | Next / previous visible framed window, in creation order |
| Alt+G / Alt+R | Preview moving / resizing the focused window |
| Arrows, Space, Tab, Enter, Esc in preview | Adjust, toggle fine steps, switch mode, apply, cancel |
| Alt+1 / Alt+2 / Alt+3 | Tile left / tile right / toggle maximize |
| Alt+0 / Alt+M | Restore a tile or center any framed window / minimize |
| Alt+W / Alt+Q | Close the focused window / request Quit for its verified launch |
| Ctrl+Alt+T | Toggle quick terminal |
| Ctrl+Alt+R / Ctrl+Alt+I | Open Run / live installer |
| Ctrl+Alt+L | Request lock from Bastion |
| Ctrl+Alt+Q | Confirm sign-out (Cancel selected; Tab or Right, then Enter to sign out) |
| PrintScreen | Write a BMP under `$HOME/Pictures/screenshots` |

Shortcuts depend on the input driver delivering the expected escape
sequences. In particular Alt+Tab and Ctrl+Alt+I are indistinguishable on
the PS/2 byte stream. Search deliberately does not steal that chord.

## Graphical session ownership

Use matching development builds of Aegis (login scopes), Vigil, Bastion,
Lumen and Glyph.
Aegis remembers the UID that bound a local socket name. Each fresh Bastion
binds `/run/lumen.sock` under the service identity **before** switching
accounts. It passes the two pipes and this not-yet-listening socket as
`--bastion WRITE READ DISPLAY`. Lumen requires three distinct descriptors,
makes them close-on-exec and calls `listen` as the signed-in user. No queued
connection survives into a new login. No wire layout changed.

Lumen sends `R` after its first desktop presentation, `L` on lock, `D`
after confirmation and the last dirty-document check, and `S` only
after resolved direct waits. Bastion sends `U`
only on successful unlock. Both lock entry points stop reading the
keyboard and mouse, stop presenting frames and wait for Bastion to reply.
An invalid reply or EOF ends the compositor instead of resuming. No
password or window image crosses the channel. Unlock discards stale drag
state and forces a full redraw. Loss of the resume pipe outside lock also
ends the compositor, so restarting Bastion does not leave a competing
display server. The bound socket excludes a second binder while active.

Lumen owns confirmation for sign-out, restart and shutdown. Cancel is
the default. Close Setup first. Participating
clients report unsaved documents via `MODIFIED`. A sign-out, restart or
power-off request restores one such window and requests a normal close
instead. Resolve the prompt, then request the action again. Lumen checks
for dirty windows again after confirmation.

The matching shell and Settings send `request-restart` or `request-shutdown`
so older compositors cannot mistake a request for a confirmed action.
Legacy `reboot` and `poweroff` invocations also need local confirmation.
Lumen signals Vigil exactly once (`SIGINT` or `SIGTERM`). On failure,
dismiss Error Viewer and request the action again. On success, stop
dispatching; Vigil owns the machine-wide shutdown and final login drain.
This is not a signed-out desktop and does not produce `D` or `S`.

Confirmed sign-out stops dispatch and closes the listener **before** disconnecting the
panels. Otherwise their new hello could queue on the departing server
and fail when it exits. With the listener gone, the panels instead get
a retryable refusal. Lumen requests normal close on clean non-panel
windows, closes the connections and Quick Terminal's PTY, and drains the child
waiter for up to two seconds within Bastion's 2.5-second budget. Manager
loss also disconnects clients and drains waits, without claiming normal
sign-out. Bastion waits for Lumen. A new manual greeter
starts only after Vigil has accounted for the old login. The panels
remain boot services and reconnect.

A wait timeout or unresolved direct terminal job prevents `S`. The
matched PTY shell and Terminal report 124 for an incomplete wait. Only
after `D` can Lumen exit 124 to hand off a reviewed logout to Bastion.
This is not a clean direct wait. Even clean waits do not cover adopted
grandchildren or a compositor that never ran its exit path. Vigil
terminates remaining members of the kernel login scope and waits for
zero, including adopted children, before replacing Bastion. No window,
UID or process-group scan selects targets.

Before reading a hello, the server checks `SO_PEERCRED`. Peers with the
same UID can connect. Cross-UID clients must be UID 0 and match an exact
`/proc/PID/exe` and parent snapshot: `/bin/lumen-shell` or `/bin/citadel-dock`
under PID 1, or `/apps/disk-utility/disk-utility` under this Lumen after
its in-place administrative re-exec. Missing evidence rejects the connection.
This is an admission check, **not** a durable process-instance ID, proof
of ancestry before adoption, or isolation between logins with the same UID.

## Tracking direct launches

Lumen reserves a Glyph `launch.h` attempt before spawning. Reaching
the desktop, creating a window, drawing its first frame and reaping a
child are separate observations. For each accepted connection we check
the kernel's peer PID against the current unreaped child table, and
require its executable and parent to match. A match stores the attempt,
not a pointer into a reusable slot. Only the first `DAMAGE` on such a
link records the first `gid`. Reconnects must qualify again. A missing
match leaves an admitted client window-only. Use the matched development
Aegis that refuses PID exhaustion rather than wrapping. A stored connection
alone never suffices for a signal.

The existing `waitpid` loop retires the launch even if its last connection
has already gone. Setup retains a single attempt through in-place exec.
Files owns its openers; Quick Terminal is not a bundle. A rejected spawn
or a nonzero/signal wait adds one private failure, not a Vigil log entry.
Esc dismisses the viewer; Ctrl+L clears the app history only. No automatic
relaunch. Only a successful local force request followed by the matching
signal wait on that same attempt suppresses an abnormal exit event.

## Window close and app quit

Alt+W uses the title-bar close callback. Alt+Q is **local input**, not
an `INVOKE` command. Recheck the pending launch, peer credentials,
parent, executable, live leader and UID. Restore one modified window of
that attempt for review, including a minimized one. Do not close any
other window until the user resolves review and requests Quit again.
Otherwise send ordinary v2 close requests to that attempt's windows.
Do not infer the launch from its title, bundle ID, socket slot or PID.

Only a fully delivered Quit to one connection can start the five-second
monotonic timer. Silence means *no observed reply to Quit*, not proof
of a hung process. Never count a save decision, a hidden idle window
or time spent locked. Any client traffic, hangup, reconnect, wait, lock,
focus change or opening Overview invalidates the watch. A slow client
can withdraw even a selected prompt. On confirmation re-check the exact
attempt, PID, focused desktop window and live peer after processing
replies and waits. No timeout or IPC message sends a signal.

Only the event loop can reap that direct child. A confirmed action sends
one SIGKILL to that positive PID; neither the send nor disappearance of a
window counts as exit. No scope, process group or descendant is signalled.
Setup, Disk Utility, panels, built-ins, elevated windows and unassociated
clients (including Files-launched openers) cannot be targeted. Terminal
can quit cooperatively but isn't a force target because it owns PTY jobs.
Build with matching `launch.h` and `libglyph.a`; the wire ABI is unchanged.

The shell and dock are non-focusing panels. `C_PANEL_CLEAR` is transparent
to hit-testing as well as painting. An outside press or bare Escape sends
the expanded top panel a negative focus event to dismiss its popover,
without focusing the panel or sending Escape to the current document.

## Adaptive clients

With a development Glyph SDK that defines `LUMEN_WIN_FLAG_ADAPTIVE`,
an ordinary window can request logical dimensions. The display heuristic
uses quarter steps, not a physical DPI measurement: 1× below 900 lines,
1.25× at 900, 1.5× at 1080, 1.75× at 1200, 2× at 1440 and up to 3×
at 2160. It leaves at least 800 logical pixels across when possible.
`comp_adapt_size` fits the scaled size proportionally inside the available
client area, subtracting panel reservations, title and borders. At
1600×900, for example, Calculator gets 500×675 and Settings gets
1062×738. Only a window already too large at 1× goes into compact layout.
The reply describes
real pixels exactly as before. Input is also in pixels; the application
lays out and rasterizes against its returned surface. No proxy bitmap
stretch is involved. Fixed legacy clients, fullscreen surfaces, panels
and the shell's own metrics are unchanged. Lumen scales Welcome, system
information, the error viewer, Quick Terminal's grid and header, the
switcher and confirmation dialogs. Hit tests use the painted pixel bounds.

This is a compatible create-time opt-in, not dynamic per-monitor scaling.
Use the matching v2 SDK for both sides when testing. Turning animations
off skips open, restore and focus transitions and ends any transition
on the next animation check. Preview hints and geometry are identical
with motion disabled.

## Scene and damage

`src/scene.c` uses the same painter for full and partial frames. The
backbuffer holds the last *composited* frame, not a clean copy of the
wallpaper. Restoring a small damaged area and redrawing a whole translucent
window over it would compound its shadow and sample its own pixels for blur.

For a stable stack, `repair` starts with local damage. It expands through
overlapping glass by the blur radius, reserving a second halo for sampling.
Only the first halo needs presentation. Reconstruct from the highest layer
that fully covers the affected region and has a usable backdrop. A fully
covered update still changes the retained client surface for a later raise
or switcher preview. When no blur repair is needed, panels and large client
regions reuse the same 256 KiB scratch space in strips to compare changed
row spans in RAM. A text edit and a distant status update need not send the
intervening rows to the video device.

When geometry, overlays, animation, an invalid cache or a patch exceeding
the scratch limit require repainting whole windows:

1. Invalidate glass when external damage or a changed lower layer intersects
   its bounds. A content-only change can reuse its own cached backdrop.
2. Grow the paint set until every visible surface intersecting a damaged
   area is included, accounting for shadow and animation extents. Merge
   overlapping rectangles when that costs no extra area. Disjoint stacks
   stay untouched; overflow falls back to a full repaint.
3. After consuming client updates, restore the background. In stack order,
   paint the title into the window surface. Sample the backdrop **before**
   drawing this window's shadow, then resolve the surface with coverage at
   the corners. Content callbacks paint their entire client area. Lumen
   owns the frame and does not call Glyph's standalone chrome renderer.
4. Draw transient overlays last. Present the affected rows, applying Night
   Light only at this last step. Draw the adjustment guide or a brief
   focus underline above the clean scene, below the cursor. Restore just
   the old strips and badge from the backbuffer on change. No save-under
   allocation, client repaint, recurring idle frame or blur for arrow keys.
   `syscall(515, 0)` signals presentation.

The compositor reads a chromeless proxy directly from `blit_src`. For a
regular window `client_snapshot` compares rows against the previous client
pixels on `DAMAGE`, copying changed spans into the existing local surface.
The damage bounds include the border and title offset. First presentation
and a pending full repaint use a straight copy. The result is independent
of later writes to the mapping; a chrome-only redraw never fetches pixels
from an app that's still preparing its next frame.

### Full-window glass

Lumen paints the glass title independently of client support. Clients set
`LUMEN_WIN_FLAG_GLASS` at creation to use Glyph's `material.h` format in the
body. Panels use the same bit in the previously reserved flags word.
The wire sizes, mapping, resize and DAMAGE protocol are unchanged. An
ordinary unflagged client still uses XRGB and its legacy key (`C_TERM_BG`
for proxies, `C_SHADOW` for local chrome). A literal key in a flagged
document or photo is just a color. `C_PANEL_CLEAR` still cuts holes in
panels for paint and hit testing.

The cache holds untinted RGB blurred at radius 10, not a copy of the app.
The title and body sample one continuous pane. Legacy opaque clients only
need the title strip plus the filter radius; a later keyed frame grows
the cache. `repaint` restores the whole frame for transient overlays without
forcing every lower pane to reblur. `full_redraw` also invalidates backdrops.
A new proxy waits for its first DAMAGE before joining the paint set.
An opening window damages its own bounds, including the lift, through the
final stationary frame. A moving or newly settled lower window still
invalidates overlapping panes above it. Rectangular interiors do not need
the per-pixel corner and border checks; panels retain their hole handling.

Opening windows sample the backdrop at the resting position so a short
eased lift can reuse one glass pane. During drag, allocation failure or with
`LUMEN_NO_SOFTWARE_BLUR=1`, explicit materials resolve against a neutral
theme color. Legacy keyed windows retain their tint fallback. Elevated
windows keep a solid red header, including the quick terminal.

## Window protocol

`src/lumen_server.c` handles up to eight clients and eight windows per
connection, subject to the global limit. Glyph's `lumen_proto.h` and
`lumen_client.c` are the protocol sources of truth. The initial
`lumen_hello_t` checks magic and version; subsequent messages are
`lumen_msg_hdr_t { op, len }` plus a typed payload.

| Request | Effect |
| --- | --- |
| `CREATE_WINDOW` / `CREATE_PANEL` | Create a framed app, fullscreen launcher or anchored panel. |
| `DAMAGE` | Reveal on first frame and mark client content dirty. |
| `SET_TITLE` / `SET_ADMIN` | Update the title or elevated-session indicator. |
| `RESIZE_BUFFER` / `RESIZE_SELF` | Reply to `EV_RESIZED` or resize an anchored panel. |
| `SET_MENU` / `INVOKE_FOCUSED_MENU` | Publish the active menu or deliver a selected command. |
| `ACTIVATE_WINDOW` | Raise or restore by global id. |
| `INVOKE` | Resolve a shell action or `/apps` bundle. |
| `DRAG_START` | Transfer the current content drag to the compositor. |
| `COPY` / `PASTE` | Store a typed session selection or send `EV_PASTE` to the focused requester. |
| `MODIFIED` | Set or clear an unsaved-document flag on the requesting client's window. |
| `MEDIA_VOLUME` | Accept a 0–100 playback level from the top panel and save it for the active session. |
| `DESTROY_WINDOW` | Release window, mapping, descriptor and proxy. |

Creation and resize return geometry and a `memfd` via `SCM_RIGHTS`. Lumen
maps it read-only. The client draws privately, copies into the shared buffer
and sends `DAMAGE`. The server sends input, focus and close requests over
the same stream. The dock subscribes to `WINDOW_LIST`; the top panel gets
`MENU_STATE`. EOF tears down the connection and its windows.

### Live preferences

Once a second Lumen reloads the active user's Glyph preferences. On a change
it sends one empty `EV_THEME` per glass-capable app connection. Each client
reloads its own preferences and repaints. The shell and dock start outside the
user session, so they get `EV_PANEL_THEME` instead, both at panel creation and
on change. The payload is a snapshot of display preferences and media volume,
not a home directory or wallpaper path. The shell submits its slider on release;
Lumen reports a failed save and sends the previous value back to the panel.
Playback gain is applied in Tunes and Video, not by the compositor.

### Focused menus

`src/menu.c` bounds the counts and emits only the v2 layout. Unknown
`SET_MENU` lengths are reported and the sending connection is closed. The
app creates windows with connection-local IDs, so both Files and Editor can
call their first window `1`. The top panel receives the **global** ID in
`MENU_STATE` so it can distinguish those windows and close an open dropdown.
The actual `MENU_INVOKE` still goes to the app using its **local** ID.

Alt+/ enters menu navigation on the supervised `/bin/lumen-shell`
connection only. Lumen sends `EV_KEY` `0xf5`, then only arrows, Tab,
Space and Enter. Opening a notification does not start navigation. Esc,
focus changes, lock and other shortcuts cancel it. Ordinary typing
dismisses the menu and still goes to the document. Quick Terminal keeps
its Alt sequences. A selection must match the global window ID at the
press or keyboard activation and a nonempty command in the last published
menu. Replacing that menu invalidates any outstanding selection.

Each panel connection remembers its last complete snapshot. A new panel
therefore gets the current menu even when focus hasn't changed. Stack changes
and focused-app publications trigger updates, not every compositor tick. The
empty state clears the bar once; it is also the initial state of a new shell.

## Integration and verification

Build Lumen, panels, Setup and applications together against Glyph 2.0.0.
Glyph 1.x used the same v1 handshake for two incompatible menu layouts.
Lumen now answers an unsupported hello with status 1 and closes before
registering the client. Protocol 2 fixes both `SET_MENU` and `MENU_STATE`
at 6×12 (2,504 bytes). Do not deploy this server with v1 binaries.

Run `make test GLYPH_SRC=/path/to/glyph` with the matching Glyph sources.
This compiles the actual window management and scene code for the host,
using test doubles for sockets, app discovery, icons and screenshot I/O.
It compares partial frames to clean repaints, including padded pitch,
overlap, glass, and Night Light. It also checks keyboard capture, cancellation,
resize request counts, focus and reduced motion, adaptive client dimensions,
and scaled guide, search and confirmation hit testing through 3840×2160.
`tests/menu.c` separately uses a real socket pair and Glyph's client codec
to exercise size rejection, panel snapshots, menu invocation and clearing.

For integration, boot a desktop image with both rebuilt packages. Check
`[BASTION] greeter ready`, `[LUMEN] ready`, `[SHELL] ready` and `[DOCK] ready`.
Launch Files from Welcome search, snap it left, minimize, search for Files
and choose Restore. Open its Files menu, then tile Editor on the right.
Toggle the quick terminal and check that typing returns to the previous
app. Repeat with light mode and animations disabled.
