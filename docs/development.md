# Build, test and document

Run commands from the checkout on the development host. README.md lists build
prerequisites and AGENTS.md records detailed contributor rules. Build artifacts,
images, generated documentation and test logs belong under BUILD_DIR (build by
default), not in the source tree. Use 32 build jobs on the 9950X; recheck resources
and CPU topology on other hosts.

## Common commands

```sh
make -j32             # Kernel and bundled userspace prerequisites
make test             # Host policy, parser and lifetime checks
make demo             # Fresh ext4 root, graphical login and TVVT desktop
make docs             # HTML guides plus API/source reference
```

Demo replaces its selected root image on every launch. For persistent data use
`make run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img`. Both paths retain normal
hardware discovery and admission; demo disables boot self-tests, not safety checks.
Select `ROOT_FS=ext2` for a new legacy image. Use `ROOT_OPTIONS` to set the
[ext4 journal policy](ext4.md#journal-policy). See [writable roots](writable-filesystems.md) for offline checking and shutdown.

## Live USB

`make -j32 live-usb` builds a standalone GPT image at
`build/live-usb/images/tunix-live-usb.img`. Boot it via the firmware's UEFI
removable-device entry. The image contains the demo package set and a writable
16 GiB [ext4](ext4.md) root on the stick. It uses the normal login prompt with the demo
`root` account and an empty password. Set `LIVE_USB_LOGIN=firstboot` to set up a
password-protected administrator instead. This profile uses loopback networking
and leaves internal storage outside the boot stack.

`ROOT_SIZE_MB`, `PORTS`, package cache and lock options, and `LIVE_USB_IMAGE`
select the size, packages and output. The builder refuses to replace an
existing image. The destination USB drive must hold the full image including
the EFI partition.

To grow the ext4 root on a larger stick before its first Tunix boot:

1. Write the **whole image** to the stick. Open that device in GParted on Linux and, if prompted, move its backup GPT to the end.
2. Unmount partition 2 if Linux mounted it. In **Resize/Move**, extend its **right edge** into the free space. Keep its start and partition 1 (the ESP) in place.
3. Apply the operation so both partition 2 and its ext4 filesystem grow. Shut down Linux and choose the USB device in the firmware's UEFI boot menu.

See the [GParted manual](https://gparted.org/display-doc.php?name=help-manual).

`make test-live-usb IOMMU_TEST_VENDOR=amd` grows a copy of the image before its
first boot, then checks the larger root, USB keyboard login, persistence across
reboot and clean power-off.

## What belongs in the guide

Document supported behavior, authority, failure modes and how to verify a
change. Include a hardware detail when it explains a specific constraint
or a narrowly matched workaround. Give commands with prerequisites and
expected outcomes so readers can repeat the checks on another machine.

Keep captures, per-boot numbers and survey inventories under `BUILD_DIR`.
When a measurement determines a default, explain the tradeoff and how to
retest it. Remove completed checklists once the contract is documented.
Preserve upstream attribution and source pins.

## Source headers and comments

Keep the interpreter or XML declaration first. Start original Tunix code
with the SPDX identifier `GPL-2.0-or-later` and the copyright year and
holder in the language's comment syntax. Preserve third-party licenses,
attribution and generated data. Keep changes to imported code identifiable.

Use the root `.clang-format` for C and C++. Document public contracts with
Doxygen, including units, ownership, caller context and failure behavior.
Use inline comments to explain ordering, rollback and other constraints
that a reader cannot infer from the statements alone.

## Documentation build

Install Doxygen (`sudo apt install doxygen` on Debian/Ubuntu), then run `make docs`
or `make doxygen`. Open build/docs/html/index.html. BUILD_DIR or DOCS_OUTPUT can
select another destination; DOXYGEN selects the executable. Graphviz is optional
and is not required by the checked-in configuration. Diagnostics are retained in
the output directory's warnings.log. No kernel build, VM or network fetch is needed.

The build includes project-owned kernel, ABI, libc, loader and service code plus
Markdown guides. Vendored upstream implementations and generated artifacts are
excluded. API extraction is intentionally broader than current comment coverage;
an indexed symbol is not a claim that every declaration has a complete contract.

The sidebar hierarchy starts at docs/index.md, with topic landing pages under
docs/guides. Each guide belongs to one topic via `@subpage`; ordinary Markdown
links provide cross-references without assigning a second parent. When adding a
guide, add its Doxygen page ID to the appropriate topic and rebuild. Use the ID
from its generated HTML filename (without `.html`); a file link can resolve
without establishing sidebar ancestry.

Check the generated navigation as well
as warnings.log. Keep existing guide paths stable for header and external links.
Heading anchors use GitHub-style IDs, so Markdown section links also work in HTML.
In header comments, use `@ref` with the guide's page ID and a label: a bare `.md`
link can select Doxygen's source-file listing instead of the rendered guide.

## Validation discipline

Choose tests for the changed contract, then run VM tests sequentially. Architecture
changes require qualified hardware-wait, AUTO and masked fallback profiles. Pinned
performance VMs must not compete with builds/stress. CPUID advertisement alone is
not execution evidence; see [AMD](amd-validation.md) and [Intel](intel-validation.md) for host checks.

Choose the smallest guest that exercises the change. Use at least 8 GiB for
normal performance runs and reserve small guests for explicit pressure tests.

| Question | Reproducible check |
| --- | --- |
| Does each layout boot? | `test-kaslr` and `test-kaslr-uefi` each exercise all four [placement combinations](x86-execution.md#kernel-placement). |
| Did page policy help? | [VM qualification](vm-compression-validation.md) compares allocation, faults, fork, data integrity and interactive deadlines with `benchmark-vm`. |
| Do worker isolation and direct IPC compose? | [Multiprocess qualification](platform-qualification.md) covers network, rendering and content workers with `benchmark-platform` and the equivalent Linux transport workload with `benchmark-platform-linux`. |
| Can a worker draw while other jobs compete? | `benchmark-platform-tvvt` checks screen contents during a native build. It needs the saved GNU packages and an active graphics backend. |

For documentation-only edits, build Doxygen, inspect diagnostics and check links.
For comment/formatting changes, verify that non-comment source tokens are unchanged.
Document caller context, ownership, units, errors and invalidation where readers
need them. Avoid comments that merely repeat a function name.
