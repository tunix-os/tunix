# Filesystems and storage {#guide_storage}

VFS ownership, namespace authority, disk formats and persistent executable
backing.

## Names, mounts and authority

- @subpage md_docs_2vfs "VFS, device nodes, and keyboard input"
- @subpage md_docs_2vfs-foundations "VFS ownership and cache foundations"
- @subpage md_docs_2mount-filesystems "Mount administration, fstab and disk space"
- @subpage md_docs_2mount-namespaces "Process mount namespaces"
- @subpage userfs "Userspace filesystems and libfuse"
- @subpage storage_capabilities "Scoped storage authority"
- @subpage md_docs_2userspace-io "Userspace file I/O and mount views"
- @subpage filesystem_notifications "File and directory notifications"

## From a file to a block request

- @subpage md_docs_2vm-cache "Shared VM/cache contracts"
- @subpage md_docs_2filesystem-sync "Buffered I/O and synchronization semantics"
- @subpage md_docs_2storage "Kernel block I/O, AHCI and NVMe"
- @subpage md_docs_2nvme "NVMe queues, admission and failure handling"

## Disk formats and booting from disk

- @subpage md_docs_2ext4 "ext4 disk layout, journaling and recovery"
- @subpage md_docs_2ext4-validation "ext4 interoperability and performance"
- @subpage md_docs_2ext2 "ext2"
- @subpage md_docs_2fat32 "FAT32"
- @subpage md_docs_2writable-filesystems "Writable filesystems and disk root"
- @subpage md_docs_2disk-exec "Executables from ext4 and ext2"

## Reproducing and interpreting measurements

- @subpage md_docs_2storage-benchmark "Storage-only measurements"
- @subpage md_docs_2storage-gap "Investigating the 4-GiB performance gap"
