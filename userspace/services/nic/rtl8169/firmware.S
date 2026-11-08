.section .rodata
.balign 4
.global tunix_rtl8168h_firmware_start
tunix_rtl8168h_firmware_start:
.incbin "third_party/rtl8169/rtl8168h-2.fw"
.global tunix_rtl8168h_firmware_end
tunix_rtl8168h_firmware_end:
.section .note.GNU-stack,"",@progbits
