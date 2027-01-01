# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

include mk/config.mk
include mk/lto.mk
include mk/version.mk
include mk/userspace.mk
include mk/audio.mk
include mk/kernel.mk
include mk/images.mk
include mk/diagnostic.mk
include mk/qemu.mk
include mk/tests.mk
include mk/lx.mk
include mk/docs.mk
include mk/llvm.mk
include mk/ports.mk
include mk/rust.mk
include mk/firefox.mk
include mk/fs-ports.mk

.PHONY: all help clean check-tools
all: kernel

help:
	@printf '%s\n' \
	  'make docs / doxygen   Generate HTML API reference and Markdown guides' \
	  'make                  Build the freestanding x86_64 kernel' \
	  'make kernel           Build only the kernel ELF' \
	  'make userspace        Build bundled static userspace ELF programs and libc' \
	  'make sdk              Export the native static/shared C SDK under BUILD_DIR/sdk' \
	  'make llvm-cross       Build the Linux-hosted Tunix Clang and LLD' \
	  'make llvm             Package native Clang, LLD and LLVM 23' \
	  'make test-llvm        Compile, link and run C and C++ inside Tunix' \
	  'make test-fonts       Check the desktop font package selection in Tunix' \
	  'make test-https       Check HTTP/2 multiplexing, HTTP/1.1 fallback and TLS' \
	  'make test-dns-protected  Exercise HTTPS DNS and local DNSSEC with a test root' \
	  'make test-dns-protected-live  Check public DNS using production trust anchors' \
	  'make rust-deps        Resolve the existing C/C++ packages used for Rust' \
	  'make rust-cross       Build the opt-in Linux-hosted Rust toolchain for Tunix' \
	  'make rust-packages    Package native LLVM, Rust, Cargo, SDK crates, tools and rg' \
	  'make test-rust-tools  Check host wrappers, source pins and package reuse' \
	  'make test-rust        Test target ABI, runtime, networking and ripgrep in a VM' \
	  'make test-rust-native Exercise the installed native compiler and Cargo offline' \
	  'make test-cargo-http2  Fetch a crate over a local HTTPS sparse registry' \
	  'make test-rust-install Install the Rust packages with tpkg inside a fresh VM' \
	  'make test-elfx86exts   Install and run the Rust instruction inspector in Tunix' \
	  'make test-rust-selfhost  Rebuild and exercise rustc inside Tunix' \
	  'make benchmark-rust   Measure matched Rust workloads on Linux and Tunix' \
	  'make firefox          Build native Firefox ESR for demo FIREFOX=1' \
	  'make demo SUPERTUXKART=1  Include SuperTuxKart 1.5 and enable VirGL' \
	  'make test-supertuxkart  Drive a native Wayland race with GL and audio' \
	  'make test-firefox     Check ESR, SpiderMonkey, NSS and confined workers in KVM' \
	  'make test-firefox-uefi  Repeat the headless suite with UEFI' \
	  'make test-firefox-desktop  Exercise TVVT, GTK Wayland and uBlock Origin' \
	  'make test-firefox-webgl   Exercise WebGL 1 and 2 and GPU WebRender in Firefox ESR' \
	  'make test-firefox-audio   Check Web Audio samples at the virtual output' \
	  'make test-firefox-live    Open public websites in disposable Firefox profiles' \
	  'make benchmark-firefox  Measure JS, Wasm calls and browser process lifetimes' \
	  'make lxqualify        Build the offline Linux ELF and wheel checker' \
	  'make test-lxqualify   Test ELF, CET and dependency checks without running inputs' \
	  'make test-lx-linux    Run pinned Python wheels under locked SHSTK in Linux KVM' \
	  'make linux-run        Build the optional confined Linux worker launcher' \
	  'make lx-glibc         Build a private Linux glibc with Tunix image admission' \
	  'make test-lx-tunix[-uefi]  Exercise Linux workers and the loader on a disposable Tunix disk' \
	  'make lx-runtime       Stage an isolated Linux runtime under BUILD_DIR/lx/root' \
	  'make lx-packages      Package the launcher, runtime, utilities and Python for tpkg' \
	  'make test-lx-packages[-uefi]  Exercise installed Linux packages, dependencies and removal' \
	  'make test-lx-python[-uefi]    Run upstream CPython regression suites in a Tunix worker' \
	  'make test-lx-qualification[-uefi]  Compare extension evidence from Linux and Tunix guests' \
	  'make test-lx-desktop[-uefi]   Exercise Linux Wayland, D-Bus, GTK and Qt clients' \
	  'make test-lx-render    Check Linux EGL, VirGL and Wayland presentation under UEFI' \
	  'make qemu-build QEMU_VIRGL=1  Enable the private VirGL renderer for graphics tests' \
	  'make test-mesa-egl    Check EGL, OpenGL and GLES with the negotiated capabilities' \
	  'make test-virgl-pressure  Exhaust and reclaim host-visible GPU memory' \
	  'make test-virgl-cts   Run selected Khronos GL and GLES cases in Tunix' \
	  'make benchmark-virgl[-linux]  Measure command submission, drawing and pixel transfers' \
	  'make benchmark-lx[-uefi]  Compare Linux ABI, native Tunix and Linux KVM costs' \
	  'make ports-list       List native package recipes' \
	  'make ports-plan       Explain demo package reuse and rebuilds without compiling' \
	  'make ports-optimization   Show LTO and PGO selection for the current SDK' \
	  'make port-train PORT=sqlite   Train a private profile in Tunix' \
	  'make port-sample PORT=sqlite  Build a trial package with the trained profile' \
	  'make port-promote PORT=sqlite Select a qualified trial in the local cache' \
	  'make port-unpin PORT=sqlite   Return to ordinary LTO for this producer' \
	  'make port-build PORT=bash  Build/stage a package and its dependencies' \
	  'make port-test PORT=bash   Execute its declared Tunix guest qualification' \
	  'make demo PORTS="bash"    Add selected packages to the fresh root' \
	  'make live-usb         Build a standalone UEFI USB image with the demo userland' \
	  'make test-sdk[-uefi]   Test SDK programs, shared libc and plugins in Tunix' \
	  'make test-gvfs[-uefi]      Exercise GLib, dconf, GVfs and Tunix volume monitoring' \
	  'make test-userfs[-uefi]    Exercise libfuse, archive mounts, mutations and provider recovery' \
	  'make test-userfs-pressure  Run the same suite with constrained cache and dirty budgets' \
	  'make test-userfs-ssh[-uefi]  Verify SSHFS and GVfs SFTP with an authenticated OpenSSH peer' \
	  'make test-userfs-linux     Run the portable FUSE reference and async clients on Linux' \
	  'make benchmark-userfs      Compare cached and direct reads across worker counts' \
	  'make benchmark-gvfs         Measure native notifications, lookup and desktop file operations' \
	  'make test-inotify[-uefi]   Check file notifications, inotify-tools, GIO and Qt' \
	  'make test-inotify-linux    Run the common file notification suite on Linux' \
	  'make benchmark-inotify[-linux]  Measure VFS overhead, queue drains and wake latency' \
	  'make test-userland-tools[-uefi]  Test native archive/compression/text tools' \
	  'make benchmark-userland        Time codecs/timers with verified VM placement' \
	  'make benchmark-tvvt-interactive  Measure desktop keyboard-to-pixel latency under CPU load' \
	  'make test-qt6             Exercise Qt, TLS, native JIT and Qt Quick (QT6_RENDERER=egl or pixman)' \
	  'make test-tvvt-layout    Test layout geometry, transactions and widget discovery on the host' \
	  'make test-tvvt-editor    Edit a live TVVT desktop, load widgets and check recovery in QEMU' \
	  'make test-quickshell      Check the panel, client isolation and native QML models' \
	  'make benchmark-tvvt-shell  Measure Quickshell startup, idle and interaction' \
	  'make test-file-manager   Exercise Files, live changes, drag-and-drop and removable media' \
	  'make benchmark-file-manager  Measure streaming, folder churn and transfer jobs' \
	  'make test-launcher       Exercise search, activation, multiple outputs, lock and recovery' \
	  'make benchmark-launcher  Measure warm and cold activation, query latency and memory' \
	  'make test-tvvt-desktop   Check nested Wayland window management, clipboard and shell controls' \
	  'make test-xwayland       Check X11 startup, input, data transfers and server lifetime' \
	  'make test-xwayland-desktop  Exercise GLX and EGL-X11 (TVVT_NATIVE_RENDERER=egl or pixman)' \
	  'make benchmark-xwayland  Compare X11 and Wayland rendering and key-to-pixel latency' \
	  'make test-tvvt-upgrade TVVT_UPGRADE_FROM=DIR   Check migration from earlier packages' \
	  'make test-tvvt-guard     Test lock, authentication and compositor recovery' \
	  'make test-settings-tvvt  Check graphical authorization, date and time, and desktop fonts' \
	  'make test-tvvt-capture   Test screensharing consent, delivery and revocation' \
	  'make test-tvvt-hotplug   Exercise live multi-monitor changes in QEMU' \
	  'make test-audio          Check audio queues, conversion and device discovery' \
	  'make test-audio-live[-uefi]   Verify PCM with AUDIO_CONTROLLER=virtio, ich6, ich9 or usb' \
	  'make test-audio-apps[-uefi]   Exercise SDL2, ALSA and the native sound tools' \
	  'make test-audio-compat[-uefi] Check PipeWire, PulseAudio and JACK clients' \
	  'make test-audio-desktop  Check TVVT Settings, volume keys and microphone consent' \
	  'make benchmark-audio     Measure mixing and sample-rate conversion on the host' \
	  'make benchmark-tvvt-scanout  Compare eligible fullscreen presentation and composition' \
	  'make benchmark-tvvt-wc   Replay desktop input, presentation, idle and recovery checks' \
	  'make benchmark-wayland-w9  Measure TVVT latency and competing CPU, storage and GPU work' \
	  'make benchmark-wayland-keys  Measure PS/2 driver entry to Wayland key callback' \
	  'make lto-info         Show effective USER_LTO/KERNEL_LTO settings (auto/0/1)' \
	  'make busybox-build    Build the native default sh and reviewed applets' \
	  'make test-busybox-default  Check default sh, installed aliases and PS/2 jobs' \
	  'make run BASH=1       Select optional Bash (BUSYBOX=0 selects keytest)' \
	  'make bash-source      Prepare hash-pinned Bash sources and native patches' \
	  'make bash-configure   Configure Bash with native libc probes' \
	  'make bash-build       Build the reduced static native Bash executable' \
	  'make test-bash        Validate native Bash commands and PS/2/VGA/EOF' \
	  'make disk / image     Create a bootable raw disk; no filesystem' \
	  'make disk-uefi        Create an EFI System Partition with standalone GRUB' \
	  'make diagnostic-uefi  Build a self-contained physical-preflight UEFI payload' \
	  'make test-diagnostic-uefi  Boot the diagnostic profile under OVMF/KVM' \
	  'make test-diagnostic-screen  Validate screenshots with no serial device' \
	  'make test-diagnostic-fatal-screen  Check a stable NMI failure display' \
	  'make run-uefi         Boot through OVMF (also run-uefi-headless/debug-uefi)' \
	  'make test-uefi        Validate OVMF boot through the userspace prompt' \
	  'make test-keyboard-uefi  Validate PS/2 input and rendered framebuffer pixels' \
	  'make test-login[-uefi]  Type first-boot setup, password changes and four VT logins' \
	  'make test-user-service[-uefi]  Check native account/auth/store lifecycle' \
	  'make demo             Fresh ext4 desktop with graphical login (root, empty password)' \
	  'make demo DEMO_PANEL=waybar    Use the minimalist Waybar panel' \
	  'make demo QEMU_GPU_OUTPUTS=1920x1080,1280x800   Try two virtual monitors' \
	  'make demo QEMU_AUDIO=off      Omit the virtual sound device' \
	  'make demo QEMU_MICROPHONE=1   Allow the guest to request host microphone input' \
	  'make run              Boot with host CPU features and KVM; serial in terminal' \
	  'make run ROOT_DISK=1   Persistent root and recovery (new images use ext4)' \
	  'make root-check / root-repair  Check or explicitly repair an offline root image' \
	  'make root-reset       Explicitly replace root data with newly built programs' \
	  'make run-headless     Boot raw disk in terminal (Ctrl-a x exits)' \
	  'make debug            Boot raw disk paused with GDB server on :1234' \
	  'make smoke            Verify memory and interrupt self-tests in QEMU' \
	  'make test             Run host memory, ACPI, deferred-work tests with ASan/UBSan' \
	  'make test-nvme         Check kernel NVMe queues, DMA and containment (also -uefi)' \
	  'make test-ahci         Check kernel SATA DMA, flush and containment (also -uefi)' \
	  'make test-block        Check block request lifetime, queueing and cancellation' \
	  'make test-ext4         Validate ext4 metadata, extent edits and journal encodings' \
	  'make test-ext4-recovery  Replay simulated power losses with the host checker' \
	  'make test-ext4-linux   Test both directions of Linux journal compatibility' \
	  'make test-ext4-write   Guest I/O (EXT4_DATA=ordered, writeback or journal)' \
	  'make test-ext4-tools   Native mkfs, fsck, resize, tuning and file stress' \
	  'make test-queued-spinlock  Opt-in 16-thread host contention stress (CPU intensive)' \
	  'make test-service-signing  Check Ed25519/SHA-512 records and build-key lifetime' \
	  'make test-service-policy   Check compiled service-role ceilings and denial rules' \
	  'make test-service-instance Check role-instance binding and retained-slot accounting' \
	  'make test-service-launch   Check controlled launches and service execution (also -uefi)' \
	  'make test-service-images   Boot signed/tampered images (also -uefi)' \
	  'make test-service-state  Validate private service protocol, lifecycle and credits' \
	  'make test-device-contract  Validate device lifecycle, retirement and checked ranges' \
	  'make test-pci            Validate copied PCI/IOMMU firmware and bounded discovery' \
	  'make test-iommu-boot     Check normal IOMMU boot, keyboard and SCI (also -uefi)' \
	  'make test-pci-discovery  Compare BIOS Q35 inventory with QMP (none/VT-d/AMD-Vi)' \
	  'make test-pci-discovery-uefi  Same discovery matrix with OVMF' \
	  'make test-pci-legacy     Check the read-only CF8/CFC diagnostic transport' \
	  'make test-service-execution  Validate copied/shared services in KVM (2 vCPUs)' \
	  'make test-service-demo  Run production service demo (also test-service-demo-uefi)' \
	  'make benchmark-service  Pinned copied/shared service baseline (2 vCPUs)' \
	  'make test-nic-mq       Protected multiqueue NIC lifecycle (also -uefi)' \
	  'make benchmark-network  Pinned application/stack/two-NIC comparison (2 vCPUs)' \
	  'make benchmark-network-checksum  Separate pinned local checksum comparison' \
	  'make test-libc-format Compare native formatter with host libc (x86-64-v3)' \
	  'make test-libc-scan Compare native floating parser with host libc' \
	  'make test-faults      Verify paging, guards, aliases, and TLB protection in QEMU' \
	  'make test-interrupts  Verify descriptor tables, interrupt return, and fatal exceptions' \
	  'make test-platform   Verify SMP, Q35 HPET, PM fallback, and sparse CPU IDs' \
	  'make test-xstate     Verify preemption, SIMD/TLS state and forced fallbacks' \
	  'make test-baseline   Verify rejection of CPUs below the minimum ISA' \
	  'make test-kaslr[-uefi]  Check all four physical and virtual kernel placement policies' \
	  'make test-aslr-unseeded   Require boot refusal before init without a trusted seed' \
	  'make test-random-unseeded   Exercise an explicitly unseeded diagnostic image' \
	  'make benchmark-vm     Measure page sizes, latency, COW, remap and cache faults' \
	  'make benchmark-vm-fragment   Compare THP compaction under fragmentation' \
	  'make benchmark-sha256            Measure complete SHA-256 messages in the kernel' \
	  'make benchmark-platform[-uefi]   Run the confined multiprocess workload' \
	  'make benchmark-platform-linux    Run the same RPC protocol on Linux in KVM' \
	  'make benchmark-platform-tvvt     Render with an isolated worker during a native build' \
	  'make test-kvm        Verify common TSC, TLB flushes, wakes and clock/HLT fallbacks' \
	  'make test-kvm-monitor Verify native monitor waits (KVM cpu-pm opt-in)' \
	  'make test-shared-resize[-uefi]  Production shared-memory resize and wait tests' \
	  'make benchmark-shared-resize   Pinned VM copy/fault and resize measurements' \
	  'make test-userspace   Validate process, COW, clone, signals, exec and device IRQs' \
	  'make test-cet         Validate user CET/PKRU and deliberate kernel shadow faults' \
	  'make test-pthreads    Validate pthread lifecycle, TLS, keys and reclamation' \
	  'make test-thread-runtime  Validate all six pthread runtime stages' \
	  'make test-sync        Validate process-private pthread synchronization' \
	  'make test-user-waits  Qualify/measure optional user wait helpers on the host' \
	  'make benchmark-userspace  Measure synchronization; retain samples/metadata' \
	  'make benchmark-scheduler-baseline  Compare pinned single/split-LLC IPC baselines' \
	  'make benchmark-scheduler  Measure controlled scheduler workloads and counters' \
	  'make test-scheduler-model  Check rational/integer accounting and intrusive fair queue' \
	  'make test-service-stream[-uefi]  Validate independent service-backed libc I/O' \
	  'make test-keyboard    Validate PS/2 IRQ input, VGA, devfs and terminal reads' \
	  'make test-user-irqs   Run the userspace suite including a real PIT driver' \
	  'make benchmark       Measure IRQ, clock and memory paths using host CPU/KVM' \
	  'make qemu-build       Build the local QEMU 11.1.2 checkout (GTK/KVM/TCG)' \
	  'make check-tools      Check tools for build, images, and QEMU' \
	  'make clean            Remove generated build artifacts' \
	  'Overrides: CROSS=x86_64-elf- QEMU_MEMORY=128M QEMU_CPUS=4 DISK_SIZE_MB=64' \
	  'Debug: LOG_LEVEL=0..4 SELF_TESTS=0|1 SCHED_DEBUG=0|1' \
	  'Fallbacks: FORCE_XAPIC=1 FORCE_COUNTDOWN=1 FORCE_REFERENCE_CLOCK=1' \
	  'State: FORCE_FXSAVE=1 FORCE_XSAVE=1 FORCE_XSAVEC=1 FORCE_MSR_TLS=1' \
	  'VMs: make qemu-build first; local QEMU 11 with CET-capable KVM' \
	  'Tuning: KERNEL_TUNE=generic; MONITOR_IDLE=0 disables shallow monitor waits'

check-tools: check-qemu
	@for tool in "$(CXX)" "$(CC)" "$(LD)" "$(GRUB_FILE)" "$(GRUB_MKIMAGE)" "$(PYTHON)" "openssl" "$(QEMU)"; do \
	  command -v "$$tool" >/dev/null || { echo "Missing tool: $$tool" >&2; exit 1; }; \
	done
	@test -f "$(GRUB_DIR)/boot.img" || { echo 'Missing GRUB i386-pc BIOS modules' >&2; exit 1; }
	@echo 'Build, image, and VM tools found.'

clean:
	$(PYTHON) tools/clean.py "$(BUILD_DIR)"
