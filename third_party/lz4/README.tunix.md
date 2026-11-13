# LZ4 for VM compressed paging

Upstream: https://github.com/lz4/lz4

Pinned v1.10.0 commit `ebb370ca83af193212df4dcbadcc5d87bc0de2f0`.
Archive SHA-256: `eb1a93e934d4fd29df6e2061ba0bf447568561764d758f4a5662c0e29370ffa9`.

Only the block codec and its public header are imported, unmodified. Library
source is BSD-2-Clause; retain LICENSE and upstream file notices. Kernel glue
uses freestanding mode, external resident scratch and GPR-only compilation.
No allocator callbacks, frame format, filesystem or userland utility is imported.
