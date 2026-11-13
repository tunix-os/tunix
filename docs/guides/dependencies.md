# Upstream integration {#guide_dependencies}

Tunix-specific integration notes for maintained dependencies. These pages do
not include the upstream implementations in the API reference.

- @subpage md_third__party_2lz4_2README_8tunix "LZ4 block codec"
- @subpage md_third__party_2uacpi_2README_8tunix "uACPI in tunix"
- @subpage md_third__party_2monocypher_2README_8tunix "Monocypher integration"
- @subpage md_third__party_2rtl8169_2README_8tunix "Realtek firmware provenance"
- @subpage md_qemu_2README_8tunix "Tunix development patches"

The host cryptographic differential test (`test-fortuna`) also needs OpenSSL
development headers and libcrypto (`libssl-dev` on Debian/Ubuntu). No host
cryptographic library is linked into the kernel or target libc.

Compressed-store differential tests (`test-compression` and
`test-compression-tsan`) load the host `liblz4.so.1` runtime (`liblz4-1` on
Debian/Ubuntu). Target compression links only the pinned freestanding block
codec; no host library enters the kernel.
