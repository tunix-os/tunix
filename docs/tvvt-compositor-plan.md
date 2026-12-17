# TVVT compositor milestones and shell handoff {#tvvt_compositor_plan}

The [TVVT desktop](tvvt.md) runs the [Quickshell panel](tvvt-shell.md) by
default. Waybar and panel-free sessions use the same compositor. The
[session interfaces](tvvt-session.md) describe how a panel joins the login
and what the compositor continues to own.

## Compositor milestones

| Stage | Result | Where to check |
| --- | --- | --- |
| WC0 | Established the pre-change desktop, frame and input baseline. | [Validation](tvvt-validation.md) |
| WC1 | Separated session, monitor, workspace, window and seat state. Introduced `tvvt-wc`, `tvvtt` and `twc` with upgrade aliases. | [Commands and packages](tvvt.md) |
| WC2 | Made the panel and Big Terminal optional, with multiple layer surfaces, exclusive zones, popups, independent recovery and a built-in launcher. | [Panel integration](tvvt-session.md#launching-a-panel) |
| WC3 | Gave outputs independent leases, frame scheduling and hotplug recovery. | [Display contract](display-contract.md#connecting-and-disconnecting-monitors) |
| WC4 | Added per-monitor dynamic workspaces, focus history, window moves and a persistent Big Terminal per enabled monitor. | [Navigation](tvvt-controls.md#getting-around) |
| WC5 | Added configurable bindings, approved application actions, pointer constraints, selection and drag and drop. | [Bindings](tvvt-controls.md#personal-bindings) and [terminal input](tvvtt.md#input-and-color) |
| WC6 | Added frame controls, placement, dialog handling, snap previews and custom zones. | [Window controls](tvvt-controls.md#arranging-windows) |
| WC7 | Added binary tiling, split editing, size hints and floating exceptions. | [Window controls](tvvt-controls.md#arranging-windows) |
| WC8 | Added fractional scale, viewports, rotation and presentation feedback. | [Frames](tvvt-session.md#frames-and-output-changes) |
| WC9 | Added idle handling, blanking, authenticated locking and protected recovery. | [Guarded login](tvvt-session.md#lock-authority-and-recovery) |
| WC10 | Added explicit consent, screenshots, revocable streams and sharing controls. | [Capture](tvvt-session.md#capture-and-revocation) |
| WC11 | Added the overview, thumbnail moves, shadows, interruptible transitions and reduced motion. | [Appearance](tvvt.md#appearance) |
| WC12 | Measured damage and copies, added eligible fullscreen presentation and separated queue completion from idle hotplug wakeups. | [Frame measurements](tvvt-validation.md) |
| WC13 | Exercised package upgrades, the shell boundary, failure recovery and the performance comparison in virtual machines. | [Test matrix](tvvt-validation.md) |

The per-workspace layout model draws on [Umbriel](https://docs.noctalia.dev/umbriel/)
and the frame controls on [KWin](https://docs.kde.org/trunk_kf6/en/kwin/kcontrol/kwindecoration/index.html).
Workspaces combine [GNOME's trailing empty workspace](https://help.gnome.org/gnome-help/multitasking-workspace-behavior.html)
with [niri's independent monitor stacks](https://niri-wm.github.io/niri/Workspaces.html).

## Quickshell integration

| Stage | Result | Where to check |
| --- | --- | --- |
| Q0 | Pinned the target sources and matching build-host Qt generators. Split the runtime, development packages, QML imports and test fixtures. | [Cross build](qt6.md#cross-build) |
| Q1 | Ported Qt Core and Network to native pthreads, private waits, process creation, epoll, Unix sockets and the network provider. | [Native paths](qt6.md#how-qt-uses-tunix) |
| Q2 | Added Qt GUI, Widgets and the Wayland client plugin with raster and EGL surfaces. | `test-qt6` |
| Q2.5 | Qualified immutable code publication, capability policy and QV4 under CET before integrating Qt Quick. | [VM protocol](process-address-space.md#generated-code) and [profile grants](capability-profiles.md#generating-executable-code) |
| Q3 | Added QML, Controls, Quick, Shader Tools, ahead-of-time compilation and interpreter fallback. Checked glyph coverage and scene updates. | [JavaScript execution](qt6.md#javascript-execution) |
| Q4 | Verified private panel control, public child connections and independent panel recovery. | [Session handoff](tvvt-session.md#launching-a-panel) |
| Q5 | Ported Quickshell as a native Wayland client with layer shell, tasks, popup surfaces, process and IPC support. | `test-quickshell` |
| Q6 | Exported the session, workspaces and asynchronous read-only system observations to QML. | [Native imports](qt6.md#native-imports) |
| Q7 | Connected the per-output panel, task and workspace controls, dashboard, launcher, trusted lock and sharing review. | [Controls](tvvt-shell.md#use-the-panel) |
| Q8 | Added three layouts with a shared accent and persistent per-account selection. | [Layouts](tvvt-shell.md#pick-a-layout) |
| Q9 | Made Quickshell the default. Verified startup, idle cost, input, visible response, swap pacing, panel replacement and recovery in KVM. | [Measuring the panel](tvvt-validation.md#measuring-the-panel) |

Master, scrolling and grouped layouts remain future work. Physical multi-monitor
qualification also remains open. Exercise different connectors, clocks, power
states and bandwidth limits as the Intel provider gains support for them.
