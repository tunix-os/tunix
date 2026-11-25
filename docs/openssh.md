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
