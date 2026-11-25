# Native TLS and HTTPS tools {#https_ports}

The Wave 6 ports build OpenSSL 3.5.9 LTS, curl/libcurl 8.23.0 and GNU Wget
1.25.0 against the native SDK. Sources and platform patches are pinned in
`ports/`; installed licenses accompany the packages. These programs use Tunix's
socket/libc dispatch and network-srv, not a Linux runtime or a second network stack.

## Installation and trust

Demo includes `openssl`, `ca-certificates`, `curl` and `wget`. Libraries/headers
install under `/usr/lib` and `/usr/include`; commands use `/usr/bin`.
OpenSSL configuration is `/etc/ssl/openssl.cnf`. Both clients verify certificates
and hostnames by default against `/etc/ssl/certs/ca-certificates.crt`;
OpenSSL's `/etc/ssl/cert.pem` points to the same bundle. Wget's system defaults
are in `/etc/wgetrc`. Existing installations need an explicit offline package
refresh; building a new kernel does not install these files.

The CA package contains a checksum-pinned curl/Mozilla bundle with provenance and
MPL-2.0 license. See `ports/ca-certificates/README.md` for update instructions.
Updates are deliberate source changes, not an unverified download at build/boot.
Additional private roots can be selected with curl's `--cacert` or Wget's
`--ca-certificate`; do not disable verification to compensate for a missing root
or an incorrect realtime clock.

```
curl -fL -o /home/file.iso https://HOST/path/file.iso
wget -O /home/file.iso https://HOST/path/file.iso
curl -6 -fL -o /home/file.iso https://HOST/path/file.iso
```

Both clients retain IPv6 and use native DNS lookup. The socket header exposes
preprocessor-visible address-family constants without changing numeric ABI values.

## CPU, threading and loader boundaries

OpenSSL keeps upstream x86 assembly and CPUID/XGETBV-selected implementations,
including AES-NI, SHA-NI, PCLMUL and optional newer vector paths. Compiler baseline
flags do not replace that selection. Its OS seed path uses native getentropy;
OpenSSL DRBGs and locks use native pthread/TLS machinery. There is no custom entropy
fallback or per-operation user-srv/terminal mediation.

The ports framework handles OpenSSL's Perl Configure separately from Autoconf,
using a private writable source copy and the same isolated SDK/jobserver rules.
Its `install_sw` target installs the runtime/SDK payload. Tunix ELF links omit
unsupported symbol versioning and DT_SYMBOLIC; function-local binding retains
internal calls without requesting loader semantics that Tunix lacks. Dynamic
providers use native dlopen, with unsupported address-to-object discovery disabled.
Installed OpenSSL commands/DSOs omit debug sections to fit existing image limits;
the private build retains symbols.

OpenSSH uses the low-level EC and RSA interfaces deprecated in OpenSSL 3.0.
The build retains those interfaces and omits APIs deprecated through 1.1.1.
This profile excludes pathname UNIX BIOs, kernel TLS,
AF_ALG, secure-heap locking and application syslog/HTTP-daemon integration.
Wget NTLM is disabled; its certificate API uses modern OpenSSL entry points.
Its in-process HSTS behavior remains, but saving the shared HSTS database is
skipped when file locking is unavailable. A failed lock never permits rewriting
that file. General flock support is separate filesystem work.

## Validation

```
make -j32 test-https
make -j32 test-https-uefi
make -j32 test-https HTTPS_INTERNET=1
make -j32 benchmark-https USER_TEST_CPU_PM=1
```

Run VMs sequentially. The functional fixture uses an ephemeral local TLS peer,
with only its public certificate copied into a disposable root. Its private key
never enters the guest or the production trust bundle. Tests cover SHA/AES-GCM
known answers, authentication-tag refusal, concurrent crypto/random use, native
shared-library loading, TLS 1.2/1.3, payload hashes, unknown roots, hostname errors,
expired certificate verification, truncated-body rejection and IPv4/IPv6 transfers through the protected
NIC and QEMU NAT. Package tests retain native PIE/CET checks and e2fsck validation.

The separate benchmark enables production LTO, pins two guest vCPUs and host
helpers, and measures four 64-MiB HTTPS-to-discard transfers: one warm-up followed
by three samples. A sequential Linux curl comparison uses the same TLS peer;
client/library versions and placement are recorded because the clients differ.
The guest also compares plain HTTP and times the Wget CLI against the same peer.
OpenSSL speed runs compare normal dispatch with `OPENSSL_ia32cap=0:0` for AES-GCM
and SHA-256. Development hosts need appropriate CPU/helper placement and hardware
wait settings; do not use these commands concurrently with builds/stress.
Results remain generated evidence under BUILD_DIR, not package contents.

## Qualified 9950X sample

The November 16, 2026 KVM run used two vCPUs on host CPUs 1/2, helpers
0/8/16/24, 1 GiB guest RAM, e1000e/QEMU NAT, common-TSC qualification and
kernel/userspace production LTO. Services retained scheduler-managed guest
placement. One warm-up preceded three measured 64-MiB transfers.

| Guest workload | Median wall time |
| --- | --- |
| curl HTTPS to discard | 2.578 s |
| curl HTTP to discard | 2.449 s |
| Wget HTTPS to discard | 3.242 s |

HTTPS added about 5.2% to the same client's HTTP time. Curl reports its transfer
interval; the Wget wrapper includes fork/exec and client startup. These timings
exclude root-disk writes and do not measure persistent-download throughput.
Linux's bare-host loopback curl sample was about 0.018 s, using curl 8.18.0 and
OpenSSL 3.5.5 rather than the guest's versions. It has no emulated NIC or guest
service path and is context, not an equivalent-VM OS comparison.

For 16-KiB crypto blocks, normal OpenSSL dispatch reached 27.18 GB/s AES-128-GCM
and 2.60 GB/s SHA-256. With dispatch masked, the respective rates were 0.256 GB/s
and 0.700 GB/s. These are one-second elapsed-time crypto samples, not network
throughput. They demonstrate effective acceleration; encryption is not the main
limit in the measured virtual-network path.

Both clients also fetched a public HTTPS page using the installed default CA
bundle without a trust override. Local peers qualified native A/AAAA DNS and
IPv4/IPv6 TLS. Preserved performance serial, runtime ELF hashes, JSON, verified affinity and launch
metadata are under `build/wave6-qualified-performance`; later functional profiles
have separate logs. Future benchmark runs use `build/ports-vm/https-benchmark-results`.
