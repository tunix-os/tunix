.section .rodata.user_images,"a"
.balign 16
.global tunix_init_start, tunix_init_end
tunix_init_start:
.incbin TUNIX_INIT_ELF
tunix_init_end:
.balign 16
.global tunix_child_start, tunix_child_end
tunix_child_start:
.incbin TUNIX_CHILD_ELF
tunix_child_end:
.balign 16
.global tunix_keytest_start, tunix_keytest_end
tunix_keytest_start:
.incbin TUNIX_KEYTEST_ELF
tunix_keytest_end:
.section .note.GNU-stack,"",@progbits
