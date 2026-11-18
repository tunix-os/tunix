# Userland profiles and roadmap {#userland_waves}

Userland sequence, following the completed ports/SDK, core utilities,
archive/text tools, terminal libraries/zsh and Vim waves. The implementation contracts live in the linked subsystem guides.

| Wave | Scope |
| --- | --- |
| 6 | [Implemented TLS/HTTPS ports](https-ports.md): OpenSSL, certificate trust, curl/libcurl and GNU wget |
| 6.5 | Local users/groups, authentication, login sessions and account-switching policy |
| 7 | Selected util-linux libraries/tools including fdisk/cfdisk, upstream less and GNU ed |
| 8 (proposed) | @subpage native_toolchain_plan "Self-hosting GNU C and C++ toolchain" |

Keep Tunix's native mount/umount/df and hardware queries where their interfaces
already meet the need. New ports use the existing pinned-source SDK workflow.

## Wave 6.5: local accounts and login

[Accounts and console logins](multi-user.md) records the implementation,
provisioning policy, private canonical database, authentication/admission
boundaries, native tools and four VTs. Existing installations keep their
accounts; fresh normal images create a regular administrator and locked root,
while demo prompts for login with a blank root password. BusyBox recovery stays independent.

The same user-srv owns future PAM-like adapters and account-switching policy.
Privileged `su`/`sudo` execution/frontends follow the qualified login path; full
PAM/module ABI, sudoers grammar and directory accounts are not implemented.
Those extensions must bind exact executable/argv/environment, caller incarnation,
namespace/confinement and terminal-child lifecycle, rather than treating a
successful password check as transferable credential authority.

## Wave 7: pager, editor and scoped storage

The [pager/editor/utility profile](wave7-tools.md) supplies upstream less, GNU ed
and selected util-linux libraries and tools. Image-file partition editing uses
ordinary VFS permissions. [Native storage authority](storage-capabilities.md)
separates bounded probing, scoped raw content IO and validated table commits,
using the existing FD capability/transfer machinery. Mount namespace authority
remains independent.

Init enrolls explicit grants into the signed storage-srv, which obtains
requester-bound administrator decisions from user-srv. Tools receive attenuated
kernel descriptors; data IO stays in kernel VFS/cache/block code. The libfdisk
adapter stages table writes privately and explicitly commits once. Interactive
planning takes no exclusive whole-medium lease. No ambient raw device nodes,
client-reported authentication results or per-read service proxy are involved.

Demo installs the ports under /usr and retains the independent BusyBox embedded
root. BIOS/UEFI disposable-disk fixtures exercise image tools and native
AHCI/NVMe administration, permissions, authentication, replacement and persistent
bytes. Physical media qualification remains separate.

Use pinned archives and small patches first; substantial adaptations can move to
maintained forks. Native CPU/CET/IFUNC policy and the Make jobserver remain intact.
All 9950X builds use -j32. Native N100 qualification remains deferred until requested.
