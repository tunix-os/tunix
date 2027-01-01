/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Tunix contributors */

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
.balign 16
.global tunix_service_trust_start, tunix_service_trust_end
tunix_service_trust_start:
.incbin TUNIX_SERVICE_TRUST
tunix_service_trust_end:
.global tunix_service_init_record_start, tunix_service_init_record_end
tunix_service_init_record_start:
.incbin TUNIX_SERVICE_INIT_RECORD
tunix_service_init_record_end:
.global tunix_service_edu_record_start, tunix_service_edu_record_end
tunix_service_edu_record_start:
.incbin TUNIX_SERVICE_EDU_RECORD
tunix_service_edu_record_end:
.balign 16
.global tunix_nic_driver_start, tunix_nic_driver_end
tunix_nic_driver_start:
.incbin TUNIX_NIC_DRIVER_ELF
tunix_nic_driver_end:
.global tunix_service_nic_record_start, tunix_service_nic_record_end
tunix_service_nic_record_start:
.incbin TUNIX_SERVICE_NIC_RECORD
tunix_service_nic_record_end:
.section .note.GNU-stack,"",@progbits

.section .rodata.user_images,"a"
.balign 16
.global tunix_nic_info_start, tunix_nic_info_end
tunix_nic_info_start:
.incbin TUNIX_NIC_INFO_ELF
tunix_nic_info_end:

.section .rodata.user_images,"a"
.balign 16
.global tunix_terminal_start, tunix_terminal_end
tunix_terminal_start:
.incbin TUNIX_TERMINAL_ELF
tunix_terminal_end:
.balign 16
.global tunix_service_terminal_record_start, tunix_service_terminal_record_end
tunix_service_terminal_record_start:
.incbin TUNIX_SERVICE_TERMINAL_RECORD
tunix_service_terminal_record_end:

#if TUNIX_BUSYBOX
.section .rodata.user_images,"a"
.balign 16
.global tunix_busybox_start, tunix_busybox_end
tunix_busybox_start:
.incbin TUNIX_BUSYBOX_ELF
tunix_busybox_end:
#endif

.section .rodata.user_images,"a"
.balign 16
.global tunix_input_start, tunix_input_end
tunix_input_start:
.incbin TUNIX_INPUT_ELF
tunix_input_end:
.balign 16
.global tunix_service_input_record_start, tunix_service_input_record_end
tunix_service_input_record_start:
.incbin TUNIX_SERVICE_INPUT_RECORD
tunix_service_input_record_end:

.balign 16
.global tunix_power_start, tunix_power_end
tunix_power_start:
.incbin TUNIX_POWER_ELF
tunix_power_end:

.balign 16
.global tunix_process_start, tunix_process_end
tunix_process_start:
.incbin TUNIX_PROCESS_ELF
tunix_process_end:

.section .rodata.user_images,"a"
.balign 16
.global tunix_loaderso_start, tunix_loaderso_end
tunix_loaderso_start:
.incbin TUNIX_LOADERSO_ELF
tunix_loaderso_end:

.balign 16
.global tunix_observeso_start, tunix_observeso_end
tunix_observeso_start:
.incbin TUNIX_OBSERVESO_ELF
tunix_observeso_end:

.section .rodata.user_images,"a"
.balign 16
.global tunix_compat_start, tunix_compat_end
tunix_compat_start:
.incbin TUNIX_COMPAT_ELF
tunix_compat_end:
.balign 16
.global tunix_service_compat_record_start, tunix_service_compat_record_end
tunix_service_compat_record_start:
.incbin TUNIX_SERVICE_COMPAT_RECORD
tunix_service_compat_record_end:

.balign 16
.global tunix_compat_run_start, tunix_compat_run_end
tunix_compat_run_start:
.incbin TUNIX_COMPAT_RUN_ELF
tunix_compat_run_end:

.balign 16
#if TUNIX_ROOT_DISK
.global tunix_doh_start, tunix_doh_end
tunix_doh_start:
.incbin TUNIX_DOH_ELF
tunix_doh_end:
.balign 16
.global tunix_doh_record_start, tunix_doh_record_end
tunix_doh_record_start:
.incbin TUNIX_DOH_RECORD
tunix_doh_record_end:
.balign 16
#endif
.global tunix_usb_audio_start, tunix_usb_audio_end
tunix_usb_audio_start:
.incbin TUNIX_USB_AUDIO_ELF
tunix_usb_audio_end:
.balign 16
.global tunix_usb_audio_record_start, tunix_usb_audio_record_end
tunix_usb_audio_record_start:
.incbin TUNIX_USB_AUDIO_RECORD
tunix_usb_audio_record_end:
.balign 16
.global tunix_hda_start, tunix_hda_end
tunix_hda_start:
.incbin TUNIX_HDA_ELF
tunix_hda_end:
.balign 16
.global tunix_hda_record_start, tunix_hda_record_end
tunix_hda_record_start:
.incbin TUNIX_HDA_RECORD
tunix_hda_record_end:
.balign 16
.global tunix_sound_start, tunix_sound_end
tunix_sound_start:
.incbin TUNIX_SOUND_ELF
tunix_sound_end:
.balign 16
.global tunix_sound_record_start, tunix_sound_record_end
tunix_sound_record_start:
.incbin TUNIX_SOUND_RECORD
tunix_sound_record_end:
.balign 16
.global tunix_audio_start, tunix_audio_end
tunix_audio_start:
.incbin TUNIX_AUDIO_ELF
tunix_audio_end:
.balign 16
.global tunix_service_audio_record_start, tunix_service_audio_record_end
tunix_service_audio_record_start:
.incbin TUNIX_AUDIO_RECORD
tunix_service_audio_record_end:
.balign 16
.global tunix_audioctl_start, tunix_audioctl_end
tunix_audioctl_start:
.incbin TUNIX_AUDIOCTL_ELF
tunix_audioctl_end:
.balign 16
.global tunix_audioso_start, tunix_audioso_end
tunix_audioso_start:
.incbin TUNIX_AUDIO_SO
tunix_audioso_end:
.balign 16
.global tunix_stream_start, tunix_stream_end
tunix_stream_start:
.incbin TUNIX_STREAM_ELF
tunix_stream_end:
.balign 16
.global tunix_service_stream_record_start, tunix_service_stream_record_end
tunix_service_stream_record_start:
.incbin TUNIX_SERVICE_STREAM_RECORD
tunix_service_stream_record_end:

.balign 16
.global tunix_network_start, tunix_network_end
tunix_network_start:
.incbin TUNIX_NETWORK_ELF
tunix_network_end:
.balign 16
.global tunix_service_network_record_start, tunix_service_network_record_end
tunix_service_network_record_start:
.incbin TUNIX_SERVICE_NETWORK_RECORD
tunix_service_network_record_end:

.balign 16
.global tunix_user_start, tunix_user_end
tunix_user_start:
.incbin TUNIX_USER_ELF
tunix_user_end:
.balign 16
.global tunix_service_user_record_start, tunix_service_user_record_end
tunix_service_user_record_start:
.incbin TUNIX_SERVICE_USER_RECORD
tunix_service_user_record_end:

.balign 16
.global tunix_login_start, tunix_login_end
tunix_login_start:
.incbin TUNIX_LOGIN_ELF
tunix_login_end:

.balign 16
.global tunix_storage_start, tunix_storage_end
tunix_storage_start:
.incbin TUNIX_STORAGE_ELF
tunix_storage_end:
.balign 16
.global tunix_service_storage_record_start, tunix_service_storage_record_end
tunix_service_storage_record_start:
.incbin TUNIX_SERVICE_STORAGE_RECORD
tunix_service_storage_record_end:

.balign 16
.global tunix_intel_gpu_start, tunix_intel_gpu_end
tunix_intel_gpu_start:
.incbin TUNIX_INTEL_GPU_ELF
tunix_intel_gpu_end:
.balign 16
.global tunix_intel_gpu_record_start, tunix_intel_gpu_record_end
tunix_intel_gpu_record_start:
.incbin TUNIX_INTEL_GPU_RECORD
tunix_intel_gpu_record_end:

#if !TUNIX_DISPLAY_DISK_ONLY_TEST
.balign 16
.global tunix_gpu_start, tunix_gpu_end
tunix_gpu_start:
.incbin TUNIX_GPU_ELF
tunix_gpu_end:
.balign 16
.global tunix_service_gpu_record_start, tunix_service_gpu_record_end
tunix_service_gpu_record_start:
.incbin TUNIX_SERVICE_GPU_RECORD
tunix_service_gpu_record_end:

#endif
.balign 16
.global tunix_display_policy_start, tunix_display_policy_end
tunix_display_policy_start:
.incbin TUNIX_DISPLAY_POLICY_ELF
tunix_display_policy_end:
.balign 16
.global tunix_service_display_policy_record_start, tunix_service_display_policy_record_end
tunix_service_display_policy_record_start:
.incbin TUNIX_SERVICE_DISPLAY_POLICY_RECORD
tunix_service_display_policy_record_end:

.balign 16
.global tunix_device_policy_start, tunix_device_policy_end
tunix_device_policy_start:
.incbin TUNIX_DEVICE_POLICY_ELF
tunix_device_policy_end:
.balign 16
.global tunix_device_policy_record_start, tunix_device_policy_record_end
tunix_device_policy_record_start:
.incbin TUNIX_DEVICE_POLICY_RECORD
tunix_device_policy_record_end:
.balign 16
.global tunix_devctl_start, tunix_devctl_end
tunix_devctl_start:
.incbin TUNIX_DEVCTL_ELF
tunix_devctl_end:
.balign 16
.global tunix_deviceso_start, tunix_deviceso_end
tunix_deviceso_start:
.incbin TUNIX_DEVICE_SO
tunix_deviceso_end:
.global tunix_device_rules_start, tunix_device_rules_end
tunix_device_rules_start:
.incbin "userspace/services/device/10-defaults.rules"
tunix_device_rules_end:

#if TUNIX_ROOT_DISK
.section .rodata.user_images,"a"
.balign 16
.global tunix_boot_ext_start, tunix_boot_ext_end
tunix_boot_ext_start:
.incbin TUNIX_BOOT_E2FSCK
tunix_boot_ext_end:
.balign 16
.global tunix_boot_fat_start, tunix_boot_fat_end
tunix_boot_fat_start:
.incbin TUNIX_BOOT_FSCK_FAT
tunix_boot_fat_end:
#endif

.section .rodata.user_images,"a"
.balign 16
.global tunix_pci_ids_start, tunix_pci_ids_end
tunix_pci_ids_start:
.incbin "data/pci/pci.ids"
tunix_pci_ids_end:

# Independent release key for disk drivers. Service image authentication uses
# its existing build-specific key and identity.
.balign 16
.global tunix_driver_trust_start, tunix_driver_trust_end
tunix_driver_trust_start:
.incbin TUNIX_DRIVER_TRUST
tunix_driver_trust_end:

.balign 16
.global tunix_virtio_net_elf_start, tunix_virtio_net_elf_end
tunix_virtio_net_elf_start:
.incbin VIRTIO_NET_ELF
tunix_virtio_net_elf_end:

.balign 16
.global tunix_virtio_net_record_start, tunix_virtio_net_record_end
tunix_virtio_net_record_start:
.incbin VIRTIO_NET_RECORD
tunix_virtio_net_record_end:

.balign 16
.global tunix_rtl8169_elf_start, tunix_rtl8169_elf_end
tunix_rtl8169_elf_start:
.incbin RTL8169_ELF
tunix_rtl8169_elf_end:

.balign 16
.global tunix_rtl8169_record_start, tunix_rtl8169_record_end
tunix_rtl8169_record_start:
.incbin RTL8169_RECORD
tunix_rtl8169_record_end:
