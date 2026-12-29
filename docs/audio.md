# Audio

Tunix applications play and record through `audio-srv`. Each device driver
publishes the formats and timing it can sustain. The mixer converts between
these and application streams. Multiple applications can play together, and
two outputs can run on independent clocks.

## Try it

`make -j32 demo` provides a VirtIO output. Use **TVVT Settings → Sound** to
pick an output or input, set its level, mute it or stop recordings. The
panel and multimedia keys control the default output. Try the same
controls in a terminal with a PCM WAVE file.

```sh
audioctl list
audioctl volume 65
audioplay example.wav
audioctl stats
```

An asterisk marks the default for that direction. To change it, copy the
current **provider:id** from the list into `audioctl -d PROVIDER:ID default`.
Add `-i` for inputs. A change affects **new opens**. Existing streams keep
their route, even when a new device appears. After unplug or restart, list
again. IDs from an earlier incarnation cannot select a replacement.

| Guest configuration | Effect |
| --- | --- |
| `QEMU_AUDIO=auto` | Demo chooses a compiled host backend with a local PipeWire or PulseAudio socket. It reports a null sink when neither is available. |
| `QEMU_AUDIO=pa`, `pipewire` or `alsa` | Select an installed QEMU host backend explicitly. This is independent of the guest application API. |
| `QEMU_AUDIO=none` | Keep the emulated device and discard playback. Use this for silent testing. |
| `QEMU_AUDIO=off` | Omit the device. This is the default on ordinary non-demo boots. |
| `QEMU_MICROPHONE=1` | Add a recording stream to the enabled sound device. A real host backend can now make host audio available to the guest. With `none` the input supplies synthetic silence. |

QEMU sound requires an IOMMU profile. Rebuild the [pinned QEMU fork](../README.md)
with `make -j32 qemu-build QEMU_BUILD_JOBS=32` after updating it. Preserve
`QEMU_VIRGL=1` if you use accelerated graphics.

### Record from the physical login

```sh
audioctl -i stats
audiorecord -t 5 example.wav
audioplay example.wav
```

In TVVT, check the requesting PID and input. Press **Alt+Y** to approve
or **Escape** to deny. An unanswered prompt expires after 28 seconds.
The recording is a new, private, stereo
48 kHz signed 16-bit WAVE file. Existing files are left alone. Use
`audioctl revoke` to stop recordings for this login. If recording ends
early, the recorder repairs the length of the regular file it created.
An output pipe cannot be rewound.

| Action | Authority and lifetime |
| --- | --- |
| Ordinary playback | A client can request a stream and set its own gain. A [confined process](confinement.md) needs `TU_ALLOW_PLAYBACK` and sees playback endpoints only. |
| Master volume, default routes and recording indicators | The kernel identifies the active local login. A remote session with the same UID has no seat authority. |
| Microphone | The physical compositor reviews each open. The request binds the process image, login, endpoint and a single pending decision. Denial, timeout or loss of the reviewer ends the request. |
| Lock, VT switch or logout | The kernel withdraws active-login channels. Capture stops and needs fresh consent after resume. Ordinary playback has a separate lifetime. Already delivered samples remain with the recipient. |
| System context | The unconfined system UID 0 outside a login can make unattended recordings for system use. A graphical root login still follows the seat review path. |
| Private loopback | A software bus for one login and UID. It only records audio sent to that bus. It cannot select a microphone or monitor other outputs. |

## Application interfaces

| Interface | How it reaches the mixer |
| --- | --- |
| Native | Include `<tunix/audio.h>` and link `-ltunix-audio`. Use `<tunix/audio_control.h>` for route change notifications and relative level controls. |
| SDL2 | The native PCM backend serves callbacks. SDL2_mixer and Chocolate Doom use it through SDL. |
| [Firefox ESR](firefox.md) | The cubeb playback backend opens native streams. Browser content gets no microphone, mixer-control or device grant. |
| ALSA | The `libasound` PCM and control plugins supply the default device. Try `aplay example.wav`, `arecord -f cd -d 5 take.wav` or `amixer`. |
| PipeWire, PulseAudio and JACK | A supervised, per-login PipeWire graph uses the native output. Use `pw-play`, `paplay`, `pw-link` or JACK clients within that session. |

These libraries target applications built for Tunix. They do not implement
Linux `/dev/snd` ioctls. Applications using native streams or ALSA work
independently of the compatibility graph. When an active output disappears,
PipeWire replaces the failed sink for new clients. It leaves old streams
disconnected. Restart playback to use the current output.

### Sharing a microphone with PipeWire

The default graph has **no microphone**. Run `pw-tunix-microphone --share`
and approve the prompt, then run `pw-record take.wav` in another terminal.
This shares the input with **all clients of the private graph**. Use
`audiorecord` for a single-client recording. Revoke, disconnect or stop the
helper to end sharing. The helper exits after its last reader disconnects.

`startwayland` supervises the graph when `pipewire-audio` is installed.
Set `TVVT_PIPEWIRE=0` before starting the session to omit it. The server
checks both UID and login identity. `pactl info` identifies the PulseAudio
server and `pw-link -i` lists the playback ports.

## Writing a native client

A stream has one logical caller. Serialize operations including close.
Supply frame counts, not bytes. Deadlines are absolute monotonic nanoseconds.
The native API uses interleaved little-endian samples. A channel mask
uses WAVEFORMATEXTENSIBLE speaker positions. Zero requests device order.

| Step | Operation | Contract |
| --- | --- | --- |
| Discover | `tunix_audio_next`, `tunix_audio_get_device` | Start enumeration with a zero cursor. `ENOENT` finishes it. A zero endpoint at open selects the default. |
| Subscribe | `tunix_audio_watch`, `tunix_audio_changed` | Poll the subscription, drain hints and enumerate again. Changes may coalesce. Close and resubscribe on hangup. |
| Prepare | `tunix_audio_open` | Supply format and direction. Zero period or capacity asks for defaults. Inspect the returned geometry before sizing buffers. |
| Transfer | `tunix_audio_begin`, `tunix_audio_commit` | One loan at a time. The contiguous span may end at ring wrap. Write playback or read capture. Commit at most the loan, including zero to cancel it. Do not retain the pointer. |
| Run | `tunix_audio_start`, `tunix_audio_pause` | Prime playback before start. Pause retains queued data. Capture starts with a fresh device boundary. |
| Wait | `tunix_audio_wait`, `tunix_audio_poll_fd` | Wait for frame credit or peer loss. For event loops, poll the borrowed FD and recheck availability. Never read or close that FD. |
| Observe | `tunix_audio_query` | Read progress, delay estimate, discontinuities and xruns locally. A torn observation can return `EAGAIN`. |
| Finish | `tunix_audio_drain`, `tunix_audio_flush`, `tunix_audio_close` | Drain playback through the mix boundary. Flush discards queued data. Neither retracts frames already in hardware. Close abandons any outstanding loan. |

After fork or exec, open a new stream. A lost endpoint can report `ENODEV`,
`EPIPE` or `ESTALE`. A revoked recording may report `ECANCELED`. Close it,
refresh the inventory and make an explicit new choice. Retrying a committed
transfer could duplicate sound.

## Mixer and drivers

The kernel checks [signed roles](service-identity.md), process incarnations,
seat epochs and device grants during setup. A private control connection
carries negotiation and peer lifetime. Two fixed-size shared objects give
each peer its own writable cursor. Only the producer can write the sample
ring. Each side validates cursor advances against its own geometry.

Each active endpoint has a scheduler-managed worker. The control thread
prepares the next stream list and filter state, publishes the list, and waits
for the previous reader before freeing it. The worker mixes in float, applies
master gain and saturates at output. Empty streams cannot hold up their
peers. Closed and paused routes need no periodic mixing.

| Backend | Userspace | Kernel boundary and limitations |
| --- | --- | --- |
| VirtIO Sound | `virtio-snd-drv` discovers direction, formats, rates and channel ranges. It owns PCM commands and split rings. | The PCI provider validates the supported modern QEMU layout and an isolated doorbell page. It owns feature selection, translated DMA, MSI-X and reset. Queue depths come from the device. |
| HD Audio | `hda-drv` walks codec widgets and selects converters, selectors and pins. | The controller provider owns checked verbs, stream programming, DMA lists and MSI. The admitted PCI IDs cover ICH6 and ICH9. HDMI/DP additionally needs a powered, display-ready path and valid ELD. Codec support alone cannot supply GPU power or link clocks. |
| USB Audio | `usb-audio-drv` selects UAC1/2 Type I PCM alternates and packets using device descriptors and supported clocks. | Kernel [xHCI](usb.md) owns isochronous transfers. The driver supports full/high speed, IN and synchronous/adaptive OUT. Asynchronous OUT requiring feedback is declined. |

For a new driver, start with `audio_port.hpp` under
`data/driver-sdk/include/tunix/driver/`. Publish after proving the hardware
format. Keep DMA private. Acknowledge playback only after its transfer
retires and tag capture completions with the submitting run. A timeout does
not prove device retirement. See the [device contract](device-contract.md).

### Timing and diagnostics

- The hardware clock returns credit. The mixer raises queued lead on
  repeated starvation or device xruns and probes lower after sustained
  progress. A period size alone does not measure end-to-end latency.
- Equal rates normally bypass the filter. Other rates use a polyphase
  low-pass converter with a supported ratio of 1:256 through 256:1.
  The service budgets one thirty-second of physical RAM across rings,
  filters, channel matrices and mix buffers. It charges allocations on
  demand and returns `ENOBUFS` before publishing a stream over budget.
  The number of events in a single wait affects wakeup strategy only.
- Use `TU_AUDIO_ASYNC` for playback fed by a separate clock. Prime half the
  ring. The occupancy servo trims consumption gradually to follow drift.
  Leave it off for a writer paced by output credit.
- `audioctl stats` reports mix periods, queued target, work time, underruns,
  overruns and hardware progress. Add `-i` for recording. Endpoint counts
  and hardware progress are different from application position.
- For hardware, `max_late_ns` is the longest observed delay between a
  driver progress report and the mixer seeing it. Completions can coalesce.
  For loopback it measures wakeup delay against the synthetic clock.
  `late` counts delays of at least one period. Queued lead can absorb a late
  wakeup, so check `hardware_xruns` and client underruns separately.

## Validation

Run one VM invocation at a time. Use `IOMMU_TEST_VENDOR=amd` or `intel`.
The hardware fixtures use diagnostic PCM and synthetic capture.

| Target with `make -j32` | Coverage |
| --- | --- |
| `test-audio`, `benchmark-audio` | Host queue, DSP and topology tests, then CPU time per five milliseconds of PCM |
| `test-audio-live`, `test-audio-live-uefi` | Rendered sample comparison. Choose `AUDIO_CONTROLLER=virtio`, `ich6`, `ich9` or `usb`. |
| `test-audio-live AUDIO_SCENARIO=loopback` | Gain, fork, simultaneous contributors and stream counts beyond the wait vector |
| `test-audio-live AUDIO_SCENARIO=routes` | Concurrent independent outputs and a default change |
| `test-audio-live AUDIO_SCENARIO=duplex` | Synthetic full duplex with pause and restart |
| `test-audio-live AUDIO_SCENARIO=reopen` | Rapid close and reopen across active and idle periods |
| `test-audio-live AUDIO_SCENARIO=stress` | Playback with CPU contention |
| `test-audio-live AUDIO_SCENARIO=recovery`, `AUDIO_SCENARIO=driver-loss` | Service, PCI or USB driver termination, stale streams and restart |
| `test-audio-live AUDIO_CONTROLLER=usb AUDIO_SCENARIO=unplug` | Unplug during playback and transfer on a replacement device, with USB keyboard input |
| `test-audio-apps`, `test-audio-compat` | Packaged native clients and session protocols. Add `-uefi` or select synthetic capture with `AUDIO_SCENARIO=duplex`. |
| `test-audio-compat AUDIO_CONTROLLER=usb AUDIO_SCENARIO=unplug` | Retire a playing sink and use three new clients on the same graph after reconnect |
| `test-audio-desktop`, `test-firefox-audio` | Real TVVT permission decisions, prompt expiry, lock and Web Audio playback |
