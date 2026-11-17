# Userland waves 6–7 {#userland_waves}

Userland sequence, following the completed ports/SDK, core utilities,
archive/text tools, terminal libraries/zsh and Vim waves. This page describes
the remaining designs; the Wave 6 implementation is documented separately.

| Wave | Scope |
| --- | --- |
| 6 | [Implemented TLS/HTTPS ports](https-ports.md): OpenSSL, certificate trust, curl/libcurl and GNU wget |
| 6.5 | Local users/groups, authentication, login sessions and account-switching policy |
| 7 | Selected util-linux libraries/tools including fdisk/cfdisk, upstream less and GNU ed |

Keep Tunix's native mount/umount/df and hardware queries where their interfaces
already meet the need. New ports use the existing pinned-source SDK workflow.

## Wave 6.5: local accounts and login

[Accounts and console logins](multi-user.md) records the implementation,
provisioning policy, private canonical database, authentication/admission
boundaries, native tools and four VTs. Existing installations keep their
accounts; fresh normal images create a regular administrator and locked root,
while demo explicitly selects root autologin. BusyBox recovery stays independent.

The same user-srv owns future PAM-like adapters and account-switching policy.
Privileged `su`/`sudo` execution/frontends follow the qualified login path; full
PAM/module ABI, sudoers grammar and directory accounts are not implemented.
Those extensions must bind exact executable/argv/environment, caller incarnation,
namespace/confinement and terminal-child lifecycle, rather than treating a
successful password check as transferable credential authority.
