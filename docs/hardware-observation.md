# Native hardware observation (initial CPU/PCI slice)

The approved broader delivery sequence is in [the work plan](hardware-observation-plan.md).
This document describes implemented behavior, not the entire planned interface.

`include/tunix/hardware_info.h` defines native syscall 550 and libc
`tunix_hardware_query`. Initialize version=1, bytes=sizeof(query), kind=CPU or PCI,
and zero all other fields. Successful requests return at most eight typed records,
a boot-local generation and continuation cursor. Repeat the returned query until
count=0. Reset generation and cursor to zero to begin another traversal.

Both current inventories are immutable after boot publication. Generation 1 is
scoped to this kernel boot, not persistent machine identity. Malformed sizes,
versions, kinds, reserved fields, generations and out-of-range cursors return
EINVAL; failed user copies return EFAULT and may partially modify output.
Ordinary unconfined processes may query; capability mode returns EPERM. There is
no delegated observation descriptor yet. Extra syscall arguments are rejected.
No query performs hardware accesses or confers device-control authority.

CPU records use dense logical CPU indexes, firmware APIC IDs, CPUID vendor and
signature, core/package identity, sibling/LLC membership masks and LLC size.
Unknown topology has clear validity bits; fallback singleton masks do not prove
physical topology. Core IDs are APIC IDs shifted by the known SMT width, and
therefore include package identity. Feature advertisement currently includes
PCID, INVPCID, WAITPKG, MWAITX, CLFLUSHOPT and PREFETCHW. The separate enabled mask
reports active PCID and CET. Wait advertisement is not CPL3 wait qualification.
Brand/model text, a full feature set, cache levels beyond LLC and wait-helper
qualification remain to be added before the planned lscpu scope is complete.

PCI records include boot-local observation IDs, segment:BDF, numeric vendor and
device IDs, class/revision, parent bridge address when known and diagnostic-only
status. Parent indexes are translated to addresses, never pointers. Overall
complete/partial/unavailable status comes from PCI discovery; absence of records
must not be interpreted as complete discovery when status says otherwise.
BAR addresses, raw config bytes, serials, grant tickets and service authority are
not exposed. Provider binding and extended capability summaries are pending.

`lscpu` and `lspci` currently accept no options or `--json`. Text uses '?' for
unknown topology. JSON contains numeric validity/feature masks from the public
header; fields whose validity bits are clear are unavailable, not measured zero.
JSON version 1 denotes this output schema. Exit status is 0 for complete output,
1 for partial/unavailable discovery or query/output failure, and 2 for usage
errors. No automatic pager or network-based ID database lookup occurs.
Both commands share the existing native utility ELF, with argv[0] dispatch.
Embedded /bin exposes them; fresh root images install them. Existing persistent
roots are preserved and can use /recovery/bin/lscpu and /recovery/bin/lspci.
Selectable columns and richer names remain pending.

`test-hardware-commands` runs production rendering with deterministic paginated
providers under ASan/UBSan, parses JSON, and checks control-byte sanitization and
option errors. The live process-info suite exercises native CPU/PCI enumeration,
continuation, invalid headers/cursors/generations, confinement and actual exec of
both commands in text and JSON modes. This adds no claim of hardware performance
or qualification of a new physical provider.

Initial slice validation (9950X): full `make -j32 test`, production BIOS and
UEFI process-info tests passed, including command execution and query rejection.
Logs are build/hardware-inventory-{host,production,uefi}.log. The first UEFI
attempt stalled in firmware before kernel output; the unchanged retry passed.
The failed transcript remains in hardware-inventory-uefi-firmware-stall.log.
No physical hardware qualification has been performed for these new commands.
