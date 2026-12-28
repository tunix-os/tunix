// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/** Tunix-private x86-64 arch_prctl selector, available only to the Linux
 * worker ABI. Argument 2 is an immutable image descriptor supplied by the
 * worker domain. Returns the ELF load bias or a negative errno. Neither an
 * ordinary file nor a mapping of its bytes grants executable authority.
 * @see @ref linux_abi "Confined Linux workers"
 */
#define TU_LX_MAP_IMAGE_V1 0x54550001

/** Submit a native DNS question through the process network context.
 * Requires TU_ALLOW_RESOLVE. Returns a close-on-exec result descriptor.
 * This operation never grants network configuration authority.
 */
#define TU_LX_RESOLVE_V1 0x54550002

/** Optional adapter services. FD binding requires the same description,
 * rights and revocation protocol as native I/O. No provider controls are
 * reachable. WAIT_INFO publishes the common CPU feature set, not proof
 * that an actual userspace wait succeeds.
 */
#define TU_LX_BINDING_V1 0x54550003
#define TU_LX_WAIT_INFO_V1 0x54550004

/** Open a render client by endpoint name (arg 2) and socket flags (arg 3).
 * Requires TU_ALLOW_RENDER. The scope is fixed by the kernel. This cannot
 * discover arbitrary service endpoints or import a device capability.
 */
#define TU_LX_RENDER_V1 0x54550005

/** Attach or detach a render buffer offered to this worker image.
 * Argument 2 points to a tunix_display_surface. Requires TU_ALLOW_RENDER.
 * The driver chooses the buffer. No physical address, device handle or
 * display lease can be supplied by the client.
 */
#define TU_LX_RENDER_MAPPING_V1 0x54550006
