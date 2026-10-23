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
.balign 16
.global tunix_ldso_start, tunix_ldso_end
tunix_ldso_start:
.incbin TUNIX_LDSO_ELF
tunix_ldso_end:
.balign 16
.global tunix_testso_start, tunix_testso_end
tunix_testso_start:
.incbin TUNIX_TESTSO_ELF
tunix_testso_end:
#if TUNIX_BASH
.balign 16
.global tunix_bash_start, tunix_bash_end
tunix_bash_start:
.incbin TUNIX_BASH_ELF
tunix_bash_end:
#endif
.balign 16
.global tunix_service_demo_start, tunix_service_demo_end
tunix_service_demo_start:
.incbin TUNIX_SERVICE_DEMO_ELF
tunix_service_demo_end:
.balign 16
.global tunix_edu_driver_start, tunix_edu_driver_end
tunix_edu_driver_start:
.incbin TUNIX_EDU_DRIVER_ELF
tunix_edu_driver_end:
.section .note.GNU-stack,"",@progbits
