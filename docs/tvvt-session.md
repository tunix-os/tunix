# TVVT shell, display and session interfaces {#tvvt_session}

`tvvt-wc` owns window management, the scene and Wayland input. `display-srv`
coordinates the physical login and output handoff. Each GPU driver owns its
device and enforces the [native display contract](display-contract.md).
`twc` remains available for a small dedicated session.

TVVT also reserves a [local X display](xwayland.md). Leave `DISPLAY` and
`XAUTHORITY` intact for child applications. A client that supports both
protocols can continue using `WAYLAND_DISPLAY`.

## Launching a panel

Pass an absolute path to `startwayland --desktop --panel /path/to/program`.
The compositor launches the panel with an inherited Wayland socket. The
connection identifies the panel. A matching PID, executable name, app ID or
second connection from the same process cannot substitute for it.

Consume `WAYLAND_SOCKET` once. Start applications with the public
`WAYLAND_DISPLAY`, without the private descriptor or `WAYLAND_SOCKET`.
Keep panel control, terminal ownership and ordinary application connections
separate even when all three are in the same account.

### Keyboard focus in panel menus

Layer popups inherit the parent layer's keyboard policy. The bundled panel
requests on-demand input only while its dashboard is open.

| Transition | Seat behavior |
| --- | --- |
| A private panel popup grabs input | Stop forwarding keys to the old application while the popup maps. Ordinary taskbar buttons leave keyboard focus alone. |
| A menu opens or closes | Focus the top mapped grabbing popup of that connection, subject to layer visibility and keyboard policy. Protected input stays with the compositor. |
| The grab ends or the panel exits | Resolve the current live window or layer again. The previously focused app may have exited. |
| The menu requests the launcher or sharing review | Hide the popup first, on the same connection. Deferred destruction can leave the grab active and the request can fail with `EBUSY`. |

### Registry access

| Connection | Supported interfaces and purpose |
| --- | --- |
| Session clients | XDG shell and popups, activation with a valid user serial, decorations, dialog hints, XDG output, viewporter, fractional scale and presentation feedback |
| Focused surface | Clipboard, primary selection, drag and drop, relative pointer motion, pointer constraints and shortcut inhibition. Focus changes and object destruction terminate affected grabs. |
| Private background | One `tvvtt` per enabled monitor. Its shell and programs open their own public connections. |
| Private panel | Layer shell, foreign toplevel management, `ext-workspace-v1` and `tvvt_shell_v1`. The native login can also expose lock control. |
| Public TVVT extensions | Appearance updates, named action subscriptions and a request to open the sharing dialog |
| Native seat | Idle notifications and inhibition, native consent for output image capture and protected session locking |

Use layer surfaces with output-relative anchors and exclusive zones. Mapping,
resizing or destroying a panel adjusts the available area. Fullscreen covers
the ordinary panel layer. The compositor supervises panel and background
children independently. Panel exit withdraws its controls and reclaims the
reserved area. Without a panel, Super+Space opens the compositor's built-in
command prompt.

The [Quickshell startup script](tvvt-shell.md) reads `TVVT_RENDERER` from the
compositor. Its value is the active backend (`pixman` or `egl`). When a panel
exits abnormally before its first layer maps, the next launch also receives
`TVVT_PANEL_RECOVERY=1`. That hint lets a panel try software rendering. A
later failure after a successful map leaves the normal choice intact.
On logout, the compositor terminates and reaps the panel it launched, including
a panel with no visible windows.

### Shell state

The `tunix-wayland-protocols` package supplies `tvvt-shell-v1.xml`. Start with
the standard protocols for surfaces, workspaces and tasks. Use the private
extension for session controls that have no standard equivalent.

| Operation | Rule |
| --- | --- |
| `enumerate` | Replace the monitor list on `done`. On `changed` request a fresh snapshot. The slot is opaque and local to this session. |
| `monitor` | Coordinates and sizes are logical pixels. Cadence uses millihertz, zero when unavailable. A detached slot can retain a terminal. |
| `attach` / `detach` | Nested virtual displays only. An empty slot creates a new display. Reuse a detached slot to recover its terminal. |
| `retire` | Ask before using this on a detached terminal. Closing the private connection can hang up its PTY. |
| `subscribe_launcher` / `show_launcher` (v3) | One private shell connection offers the [launcher](launcher.md). The compositor names the target output and issues a single-use serial. |
| `finish_launcher` / `launcher_closed` (v3) | The shell requests dismissal or activation. Dispatch only after a positive acknowledgment for this serial. |
| `resume_launcher` (v4) | Reuse the admitted overlay on its original output. The client must submit a fresh frame after the new request. The old layer ID can never authorize a selection. |
| `observe_layout` / `layer_placement` (v5) | Subscribe to output-local positions of the shell's own layers. Use 0 to stop, 1 for geometry or 2 to include overlap with visible application windows. Use a fresh layer tag for each incarnation and discard it on removal. |
| `edit_layout` (v5) | Toggle the [editor](tvvt-shell.md#edit-the-desktop) on the named output. An empty name cancels editing on lock. |
| `action` | Submit a [desktop action](tvvt-controls.md) by name and argument. Results for modifying requests arrive in order, with zero for success or an errno value. Command execution remains local to the shortcut file or launcher. |
| Workspaces | Use the workspace handle and ID. Visible numbers change after collection. A monitor group can gain and lose workspaces during a move. |
| Taskbar | Enumerate application windows, including minimized windows, through foreign toplevel management. Background terminals are absent. |

A shell should rebuild state after every reconnect. It cannot assume output
order, monitor dimensions or a fixed number of surfaces. A compositor
restart ends the Wayland connections. Clients must reconnect in a new
session. See the [validation matrix](tvvt-validation.md) for failure tests.

### Application actions

1. Have the user assign `notify NAME` in the shortcut file.
2. From a focused surface request `tvvt_action_manager_v1.subscribe` with a
   current input serial, that surface and `NAME`.
3. Wait for state 1. State 0 ends the subscription. The user must approve
   the request and only one owner can hold a given name.
4. Handle `activated`. No raw key events or injection rights accompany the
   event. Release the object when finished. Reload withdraws approvals.

The compositor declines requests if the entire action name, requester or
approval choices cannot be displayed. Changing the position of a monitor
cancels an open prompt.

Focus-dependent shortcut inhibition lets an application handle ordinary
bindings. Physical VT switching, the recovery chord and the configured lock
binding remain available.

## Frames and output changes

The session can open heads admitted together by its seat provider. A
provider with a single primary grant remains a single-monitor provider.
Discovery can span multiple devices, but this desktop does not combine
unrelated providers in one scene. The current wlroots 0.20.2 scene uses
a 64-bit output visibility mask. TVVT checks that upstream limit before
adding an active output. Workspace and terminal counts are independent
of the mask.

The native backend maintains separate output leases, damage and completion
queues. A busy presenter holds its own source until acknowledgement. Another
output can continue submitting. Scene coordinates remain logical while the
buffers, strides and capture extents use physical pixels.

### Configuring a layout

[Display settings](tvvt-controls.md#displays-and-scaling) uses
`tvvt_display_manager_v1`. A client receives logical positions, scales in
120ths, physical mode sizes and refresh rates in millihertz. A scale of
150 means 125%. A primary display and any extended displays form one
edge-connected, non-overlapping desktop. A mirror occupies no logical space.

| Phase | Owner and guarantee |
| --- | --- |
| Snapshot | TVVT holds one inventory per revision. Head and mode indices belong to that client's snapshot. Only a mapped, keyboard-focused client can ask to apply a complete proposal. |
| Preview | The compositor obtains consent, drains outstanding presents and rechecks [provider modes](display-contract.md#desktop-modes). It opens changed leases, then publishes the layout. Outputs can switch at different physical instants. |
| Decision | Compositor buttons become active after presentation. Only explicit confirmation saves the layout. Timeout, client loss, locking or a stale inventory cancels the preview. |
| Recovery | Revalidate before restoring. If a sink disappeared, use the surviving hardware. A separate 20-second watchdog in `display-srv` can withdraw a stalled preview and recover the text seat. |

Preferences live in `$XDG_CONFIG_HOME/tvvt-wc/displays/` (default
`~/.config/tvvt-wc/displays/`). A topology hash picks a candidate file.
TVVT verifies the complete set of monitor identities and resolves timings
again. Identical monitors require distinct durable connector keys. Ambiguous
matches stay session-local. Files contain neither grants nor live object IDs.

Mirrors sample the primary image, including the software cursor. A busy
mirror skips intermediate frames and catches up after retirement. It never
creates a second panel or terminal. Mirroring requires composition on the
source, while unrelated screens keep their direct scanout eligibility.

### Input and frame timing

Without a hardware vblank timestamp, each output uses its refresh rate to
pace continuous updates. An idle output can draw immediately. A busy one
can advance its next repaint when the focused window responds to a key
or pointer button press.

The compositor times the forwarded press locally. The first damaged commit
from the same view must arrive within one refresh interval. Only the
start of a burst can advance the timer. Motion, background submissions
and repeated commits cannot keep advancing it. If a presentation is
already in progress, the next frame still waits for its retirement.
Nested outputs follow the parent compositor's clock.

### Output ownership

| Path | Data movement and lifetime |
| --- | --- |
| Pixman | Render into a leased target and submit changed rectangles. Do not write a held target until the provider authorizes reuse. |
| EGL composition | Import an immutable Mesa leaf from the admitted provider or upload checked SHM damage. Keep an independent texture reference for future redraws. Render damaged regions into the persistent target. |
| Eligible fullscreen EGL client | wlroots checks visibility and geometry. The native backend also checks provider, format, extent, transform and lease. A compatible immutable buffer can go directly to the presenter. An overlay, required composition or pending readback can force composition. A device-side blit may still occur. |
| Presentation | Report a completed submission with the monotonic observation time. Keep hardware vblank and hardware clock flags clear without independent evidence. |
| Hotplug | Reconcile provider and output identities against a complete inventory. Revoke affected shares, migrate stranded workspaces and retain disconnected terminal slots. With no outputs, park the scene until a usable monitor returns. |
| VT change | Stop presenting and release the native grants before acknowledging suspension. Re-enumerate, restore the scene and repaint on resume. |

## Lock authority and recovery

A manual lock or idle timeout protects the existing login. An idle inhibitor
must belong to a mapped, visible surface. Output blanking uses a provider's
verified blank-on-retirement behavior where available and a black scene
elsewhere. Blanking alone does not authenticate a user.

1. Stop normal input, cancel grabs and sharing, and cover the outputs.
   `display-srv` takes over the guarded seat. The kernel retains the guard
   across process replacement.
2. The trusted greeter presents the unlock prompt on the active outputs.
   A panel using `ext-session-lock-v1` gets confirmation only after protected
   output is established. This is a restricted integration. The panel can
   select the layout and accent, but its own buffers never serve as password
   UI. A panel unlock request alone cannot release the guard.
3. `user-srv` checks the existing account. The approval belongs to this
   login and lock attempt. A stale response or a replacement greeter cannot
   authorize a different attempt.
4. Resume the surviving session after approval. If its compositor died,
   recover the protected login first. A VT switch or a service restart
   must never uncover the old session before authorization.

## Capture and revocation

Applications use an output source from `ext-image-capture-source-v1`
and request frames through `ext-image-copy-capture-v1`. The compositor owns
the prompt. `tvvt_settings_v1.review_sharing` lets a focused settings client
open the review dialog. Only the compositor receives its answers.

| Phase | Contract |
| --- | --- |
| Consent | Show the requester and source. Wait for the prompt to be presented before accepting approval. Grant one frame or a stream. |
| Issue | `tunix_capture_grant` binds a private descriptor to the seat generation, login, compositor and connecting peer images, account, provider and output revision, dimensions, transform and scope. |
| Request | Sample compositor-owned pixels for waiting requests. A consumer holding its last buffer never owns a scanout target. Cursor-inclusive and cursor-free samples are separate. |
| Delivery | Revalidate with `tunix_capture_deliver` immediately before the userspace copy. A single-frame grant is spent even on a subsequent copy failure. Only checked SHM destinations are supported. |
| End | Stop on denial, peer loss, revoked authority, source change, suspension, lock or explicit withdrawal. Old grants cannot follow a new image or source. |

The compositor remains trusted with the scene. The kernel checks release
authority and identity. It neither renders pixels nor gives the requester a
seat descriptor. Local screenshots use a worker for PNG encoding. External
recording currently uses a CPU readback and copy. Do not infer zero-copy
video encoding or a portal implementation from the capture protocols.
