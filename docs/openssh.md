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
account and accepts password and public-key logins from Linux. The Linux client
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

Choose a different host port with `make demo DEMO_SSH_PORT=2223`.
Set `DEMO_SSH_PORT=` to skip SSH provisioning and forwarding. Isolated
network and NIC-free demos also skip both.

### Other installations

The package installs `/etc/sv/sshd` under runit with a `down` file. New images
reserve UID/GID 9 for the listener and monitor and 10 for the pre-auth parser.
Both accounts are locked. On an existing installation verify those identities before enabling the daemon. Generate a unique host key on
each machine. The private key must be readable by the listener.

```sh
ssh-keygen -t ed25519 -N '' -f /etc/ssh/ssh_host_ed25519_key
chown 9:9 /etc/ssh/ssh_host_ed25519_key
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
The listener binds port 22 through `network-srv`. Its connection monitor sends
passwords to `user-srv` over a private capability-scoped connection. The pre-auth
packet parser enters capability mode. A successful session receives the account's
credentials, supports a Tunix PTY and can run the built-in SFTP subsystem.
The approved monitor verifies the SSH signature and its connection binding.
An administrator who approves this monitor trusts it to attest proof of key
possession. A compromised monitor could falsely attest possession of an
otherwise authorized key.
`user-srv` checks account status and reads the account's own
`~/.ssh/authorized_keys` before the key offer and again before session admission.
Use a bare public key with an optional trailing comment. Directories and the
regular key file must be root- or account-owned, without group/other write
permission or symlink traversal. Option-bearing keys and certificates are
unsupported and cannot authorize login. The shipped configuration supports
single-factor password or key login. The grant-free pre-auth parser runs as
UID 10. The listener owns the mode-0600 host key. To require keys on all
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

Before bulk TCP send windows and stream-read batching, the 9950X with two same-LLC vCPUs and e1000e delivered
41 MiB/s with AES-128-GCM and 36–41 MiB/s with ChaCha20-Poly1305. Reversing
the flow on the same host-forwarded port gave 80 MiB/s into the Tunix server
with AES-GCM, including hashing in the guest. The raw TCP control
reached 51 MiB/s, or 45–56 MiB/s with TCP_NODELAY. Adding a signal-mask
change and readiness poll before each nonblocking write yielded 45–53 MiB/s.
The Tunix client received at 85–92 MiB/s with AES-GCM and sent at 43–50 MiB/s.
These measurements describe the QEMU user-network path. Guest OpenSSL processed
16 KiB AES-GCM blocks at 26.8 GB/s in isolation. With virtio-net, AES-GCM
server output also reached 41 MiB/s, while the plain TCP_NODELAY control
reached 60 MiB/s.

On the same e1000e and guest CPU placement, four consecutive 256 MiB Tunix
server sends with AES-128-GCM measured 111.3, 137.2, 115.4 and 131.9 MiB/s
(median 123.6). The Linux guest reached 139.9–141.8 MiB/s warm over two
boots and 67–68 MiB/s with TSO/GSO disabled. Both guests served a sparse file
to a Linux host client through QEMU user networking with compression disabled.
Each sample includes a fresh session and client-side SHA-256 verification.
The sparse file isolates the SSH transmit path from physical storage throughput.
TCP and NIC owners can share a worker or hand off a
batch across workers. Connection placement contributes to run-to-run variation.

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
