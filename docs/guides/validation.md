# Testing and diagnostics {#guide_validation}

Run one VM at a time. Check the [build profiles](../development.md) before
comparing runs. Virtual devices exercise protocol behavior. Test firmware
handoff and physical DMA isolation on the target machine.

## Boot and processor checks

- @subpage md_docs_2diagnostic-uefi "Physical preflight UEFI profile"
- @subpage md_docs_2amd-validation "AMD host and MWAITX checks"
- @subpage md_docs_2intel-validation "Intel host and WAITPKG checks"
- @subpage md_docs_2hardware-survey-usb "Building a hardware survey USB"

## Application, memory and SDK tests

- @subpage platform_qualification "Testing multiprocess applications"
- @subpage dbus_validation "Testing desktop IPC"
- @subpage vm_compression_validation "Testing memory pressure and page policy"
- @subpage ports_validation "Testing ports and the SDK"
