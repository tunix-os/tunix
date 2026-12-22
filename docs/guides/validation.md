# Hardware validation and diagnostics {#guide_validation}

Dated qualification and reproducible diagnostic procedures. Physical results
apply to the recorded board/profile; virtual coverage does not qualify other
hardware.

## Boot and processor qualification

- @subpage md_docs_2diagnostic-uefi "Physical preflight UEFI profile"
- @subpage md_docs_2amd-validation "AMD return qualification (2026-10-26)"
- @subpage md_docs_2intel-validation "Intel return validation (2026-10-29)"
- @subpage md_docs_2n100-hardware "N100 physical-platform preparation"
- @subpage md_docs_2n100-handoff-work "N100 physical handoff checkpoint"

## Network and storage measurements

- @subpage md_docs_2rtl8169-throughput "N100 NIC throughput and CPU attribution"
- @subpage md_docs_2rtl8169-receive "N100 wired receive-path measurements"
- @subpage md_docs_2storage-measurements "Storage optimization measurements by stage"

## Runtime and SDK qualification

- @subpage platform_qualification "Multiprocess application qualification"
- @subpage dbus_validation "D-Bus and desktop qualification"
- @subpage vm_compression_validation "Compressed paging qualification"
- @subpage ports_validation "Ports and native SDK qualification"
