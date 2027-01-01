# Native TLS and HTTPS tools {#https_ports}

OpenSSL 3.5.9 LTS, curl/libcurl 8.23.0, nghttp2 1.72.0 and GNU Wget
1.25.0 build against the native SDK. Sources and platform patches are pinned in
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

## HTTP/2

`curl -V` reports `HTTP2` and the linked nghttp2 version. Use
`curl --http2 -sS -o /dev/null -w '%{http_version}\n' https://example.org/`
to see the negotiated protocol. HTTPS can still negotiate HTTP/1.1 when
the server lacks HTTP/2. Libcurl and [Cargo](rust.md) share this support.
The HTTP/2 library is packaged as `libnghttp2-14` and `libnghttp2-dev`.

Application traffic uses ordinary Tunix sockets. Only a system lookup
using an [HTTPS resolver](network-dns.md#encrypted-dns-and-local-validation)
uses the dedicated DNS transport.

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
make -j32 benchmark-https
```

Run VMs sequentially. Host Node.js provides the HTTP/2 peer for
multiplexing and protocol negotiation. The functional fixture uses an ephemeral local TLS peer,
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
