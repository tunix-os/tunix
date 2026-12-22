// Name, sysctl suffix and unit. Only aggregate these CPU-local counters on read.
VM_COUNTER(frame_requests, "frame_requests", "frames")
VM_COUNTER(frame_refills, "frame_refills", "batches")
VM_COUNTER(user_faults, "user_faults", "faults")
VM_COUNTER(zero_pages, "zero_pages", "pages")
VM_COUNTER(cow_copies, "cow_copies", "pages")
VM_COUNTER(pmd_promotions, "thp.promotions", "extents")
VM_COUNTER(pmd_splits, "thp.splits", "extents")
