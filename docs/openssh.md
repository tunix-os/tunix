# Native OpenSSH {#openssh_port}

The `openssh` package builds OpenSSH Portable 10.6p2 with Tunix libc, OpenSSL
and zlib. Demo includes the client, server, key and agent utilities, scp and sftp. The client uses the caller's network context and the usual
OpenSSH host-key policy. System configuration lives in `/etc/ssh/ssh_config`.
Address and service lookup use native libc. DNS SSHFP verification is unavailable.

Run `make -j32 port-build PORT=openssh` to build the package on the Ryzen host.
`make -j32 test-openssh` boots a disposable ext2-root guest and checks
unknown-host and incorrect-key refusal, public-key authentication, agent operation and file
transfer against a foreground Linux OpenSSH peer. The peer listens on loopback,
has throwaway keys and serves a fixed payload. The fixture checks its SHA-256.
The same guest starts the packaged daemon through runit, creates a disposable
account and accepts password and public-key logins from Linux.

The Linux client
checks a 4 MiB download from Tunix. A native client also logs in with a public key. The fixture checks the UID, supplementary group, home, PTY,
key-file permissions, profile revocation, root-login refusal and a two-way SCP transfer
through internal SFTP. The client also exercises the standalone SFTP helper and
IPv6. Append `-uefi` to the make target for the OVMF boot profile.

## Enabling inbound SSH

### From the host into a demo VM

Default `make demo` forwards host TCP `127.0.0.1:2222` to guest port 22.
On the guest console, log in as root and create a regular account:

```sh
useradd -m alice
passwd alice
```

On the host, run `ssh -p 2222 alice@127.0.0.1`. The demo provisions the
packaged capability profiles on its first boot and runs the ordinary sshd
under runit. The VM host key is generated locally and retained beside the
root image as `root.img.ssh_host_ed25519_key`. Check its fingerprint with
`ssh-keygen -lf build/demo/data/root.img.ssh_host_ed25519_key`. Each fresh
demo image resets guest accounts and authorized keys. Remote sessions use a
non-root account; the blank demo root password is for the local console.

Demo starts sshd on both the text-login and graphical-login images.
Choose a different host port with `make demo DEMO_SSH_PORT=2223`.
An empty `DEMO_SSH_PORT` disables host forwarding while leaving sshd
available inside the guest. Isolated-network and NIC-free demos also
start sshd without host forwarding. Use `DEMO_SSH=0` to skip both
daemon provisioning and forwarding.

### Other installations

The package installs `/etc/sv/sshd` under runit with a `down` file. Fresh images
include two locked [system accounts](multi-user.md). The listener and session
monitor use `sshd` (UID/GID 100). The pre-auth parser uses `sshd-auth`
(UID/GID 101). If installing later, create missing accounts with
`useradd -r sshd` and `useradd -r sshd-auth`.

**Check existing installations before approving the profiles.** Earlier
releases used IDs 9 and 10. Account import preserves those owners. Review
the local account numbers, host-key ownership and all three profiles
together. A package update cannot silently renumber accounts. Generate a
unique host key only on a new installation.

```sh
ssh-keygen -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
chown sshd:sshd /etc/ssh/ssh_host_ed25519_key
chmod 600 /etc/ssh/ssh_host_ed25519_key
capctl stage-package sshd openssh
capctl show sshd
capctl stage-package sshd-session openssh
capctl show sshd-session
capctl stage-package sshd-auth openssh
capctl show sshd-auth
```

Approve each profile with `capctl approve NAME GENERATION`, using its reviewed
candidate number. Remove `/etc/sv/sshd/down` and run `sv up sshd`. Use
`sv status sshd` and `/var/log/sshd/current` to inspect the daemon. Compare the
client’s first-connection fingerprint with `ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub`
on the server.

The packaged server accepts passwords and public keys for nonroot accounts with a
current, nonempty password. Create one with `useradd -m NAME` and `passwd NAME`.

For [`su` or `sudo`](account-exec.md), request a PTY with `ssh -t`. Each SSH
terminal starts with a cold sudo timestamp, including after public-key login.
The account service checks the logged-in user independently of the SSH monitor.

### Who authorizes a login?

| Participant | Responsibility |
| --- | --- |
| Listener | Owns the mode-0600 host key and binds port 22 through `network-srv`. |
| Pre-auth packet parser | Runs in capability mode as `sshd-auth` with no profile grant. |
| Approved connection monitor | Sends passwords to `user-srv` over a private capability-scoped connection. For public-key login it verifies the signature and binds it to this SSH connection. |
| `user-srv` | Checks account status and reads that account's `~/.ssh/authorized_keys` before the key offer and again before admitting the session. |
| Authenticated session | Receives the account credentials and can use a Tunix PTY or the built-in SFTP subsystem. |

Approving the monitor trusts it to attest possession of the private key. A
compromised monitor could falsely attest possession of an otherwise authorized key.

The configuration accepts a single password or a single key. For key login, use
a bare public key with an optional trailing comment. The directories and regular
key file must be owned by root or the account, with no group/other write access
or symlink traversal. Keys with options and certificates cannot authorize login.

To require keys on all
connections, set `PasswordAuthentication no` and `AuthenticationMethods publickey`
in `/etc/ssh/sshd_config` and restart the daemon with `sv restart sshd`.
The packaged configuration disables forwarding. See [capability profiles](capability-profiles.md).

## Measuring bulk transfers

Run `make -j32 benchmark-openssh IOMMU_TEST_VENDOR=amd` on the Ryzen 9950X.
Select `SSH_BENCH_NIC=virtio` to repeat with virtio-net. On another host,
set `SSH_BENCH_VCPUS` and `SSH_BENCH_HELPERS` for its topology. Run one
benchmark at a time. The fixture verifies vCPU placement and transfers 256 MiB
of SHA-256-checked data with SSH compression disabled. It measures both
directions, reverses client/server roles, and serves the same guest file over
plain TCP through a second QEMU host forward. Guest SSH client timings come
from OpenSSH's transfer report. Host client timings include connection setup.

### 256 MiB transfer results

The Ryzen 9950X fixture used two same-LLC vCPUs and QEMU user networking. Rates below are MiB/s. The sparse input isolates network and SSH send costs from physical storage throughput.

| Before bulk send windows and stream-read batching | Measured rate |
| --- | ---: |
| Tunix e1000e server send, AES-128-GCM / ChaCha20-Poly1305 | 41 / 36–41 |
| Reverse flow into the Tunix server, AES-GCM including guest hashing | 80 |
| Plain TCP / plain `TCP_NODELAY` | 51 / 45–56 |
| Nonblocking writes with a signal-mask change and readiness poll per write | 45–53 |
| Tunix client AES-GCM receive / send | 85–92 / 43–50 |
| virtio-net server AES-GCM / plain `TCP_NODELAY` | 41 / 60 |

Guest OpenSSL measured 26.8 GB/s on isolated 16-KiB AES-GCM blocks.

| Same e1000e placement, server sending to Linux host | AES-128-GCM throughput |
| --- | --- |
| Tunix after batching, four consecutive samples | 111.3, 137.2, 115.4 and 131.9 MiB/s (median 123.6) |
| Linux guest with offloads, warm over two boots | 139.9–141.8 MiB/s |
| Linux guest with TSO/GSO disabled | 67–68 MiB/s |

Each sample uses a fresh SSH session, disables compression and verifies SHA-256 on the client. Run-to-run placement can put TCP and NIC work on the same worker or require an inter-worker handoff.

The OpenSSH session worker reads child stdout from a local stream socketpair.
Allowing one read to drain the queued prefix reduced direct completion wakes
from 70,475 to 20,625 per transfer. On the same profiled runs, TCP segments per
offload submission rose from 2.0 to 5.5. The 4096-byte atomic write guarantee
continues to apply. BusyBox uses a 64 KiB buffer for bulk copies and falls back
to 4 KiB if allocation fails.

Use `SSH_AES_SAMPLES=4` for consecutive AES-GCM server sends in one boot. Each sample opens a fresh authenticated session and counts toward the
normal login rate limit. `SSH_PROFILE_TX=1` additionally collects owner counters.
For the Linux control on the Ryzen host, run
`python tools/openssh_linux_benchmark.py --kernel /path/to/vmlinuz --release RELEASE`
with the matching installed e1000e modules. Add `--software-segmentation` to
disable TSO/GSO. The helper uses the host's BusyBox and split OpenSSH binaries
in a disposable initramfs and exposes the SSH port on host loopback.
