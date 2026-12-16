# TVVT compositor milestones and shell handoff {#tvvt_compositor_plan}

The WC series makes the [TVVT desktop](tvvt.md) usable with Waybar, with an
alternative panel, or with no panel. The next project is a Quickshell front
end, `tvvt-shell`. The [session interfaces](tvvt-session.md) describe how a
panel joins the login and what the compositor continues to own.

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

Keep the Q0–Q9 port separate from the compositor. Waybar remains available.
Start the new shell as the session's panel and verify these behaviors before
considering a default change.

| Area | Integration requirement |
| --- | --- |
| Panel and launcher | Use the inherited connection for layer surfaces and controls. Start programs on public connections. Handle panel exit without logging out the user. |
| Workspace and task lists | Consume [ext-workspace-v1](https://wayland.app/protocols/ext-workspace-v1) and foreign toplevel events. Follow stable objects through renumbering and monitor moves. |
| Output changes | Rebuild per-monitor widgets from the current inventory. Handle an empty inventory, rotation, fractional scale and reconnection. |
| Lock appearance | Select a supported greeter style. Leave password entry to the trusted greeter and authorization to `user-srv`. |
| Sharing | Open the compositor's access review UI. A shell connection conveys no capture grant. |
| Performance | Repeat the same measurements under Waybar and Quickshell. Check idle repainting, input latency and work done under load. |

Master, scrolling and grouped layouts remain future work. Physical multi-monitor
qualification also remains open. Exercise different connectors, clocks, power
states and bandwidth limits as the Intel provider gains support for them.
