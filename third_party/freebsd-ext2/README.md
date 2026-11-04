# FreeBSD ext2 adaptations

Pinned origin and original SHA-256 values are recorded in source.json.
`kernel/fs/ext2_hash.cpp` adapts the upstream hash implementation, including
half-MD4 derived from the RSA Data Security, Inc. MD4 Message-Digest Algorithm.
`kernel/fs/ext2_htree.cpp` and indexed mutation code adapt the HTree traversal,
collision and split algorithms to Tunix checked byte reads and prepared edits.
Original BSD notices are preserved in adapted files; COPYRIGHT also retains
the RSA-MD notice. No FreeBSD vnode, buffer-cache or mount implementation is used.
