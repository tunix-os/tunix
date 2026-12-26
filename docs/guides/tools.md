# Terminals, commands and observation {#guide_tools}

On a disk installation, run `man tunix` to find a tool by task.
Use `man 1 workload` for resource controls, `man 8 devctl` for device
events and `man 5 fstab` for boot mounts. The embedded recovery image
provides a smaller command set.

## Accounts, terminals and daemons

- @subpage multi_user "Accounts, authentication and console logins"
- @subpage account_exec "Switching accounts with su and sudo"
- @subpage md_docs_2job-control "Job control and the userspace terminal service"
- @subpage native_ptys "Pseudo-terminals and terminal emulation"
- @subpage md_docs_2terminal-direct "Direct terminal transport integration"
- @subpage md_docs_2terminal-screen "Userspace terminal screen"
- @subpage ordinary_daemons "Ordinary daemons and cron"

## Packaging and the development environment

- @subpage userland_waves "Installed software and recovery tools"
- @subpage native_toolchain_plan "Self-hosting GNU C and C++ toolchain"
- @subpage rust_toolchain "Native Rust and Cargo"
- @subpage tpkg "Tunix packages and binary artifacts"
- @subpage native_ports "Ports framework and native C SDK"
- @subpage app_benchmarks "Application benchmarks"

## Shells, editors and utilities

- @subpage md_docs_2busybox-port "Native BusyBox port"
- @subpage md_docs_2bash-port "Native Bash port"
- @subpage terminal_userland "Terminal libraries, bc and zsh"
- @subpage vim_port "Native Vim editor"
- @subpage coreutils_port "GNU coreutils userland"
- @subpage archive_tools "Archive, compression and supporting utilities"
- @subpage wave7_tools "Pager, line editor and disk utilities"

## TLS and SSH

- @subpage https_ports "OpenSSL, certificate trust and HTTPS clients"
- @subpage openssh_port "Native OpenSSH"

## Observing and tuning the system

- @subpage md_docs_2hardware-observation "Native hardware observation"
- @subpage device_management "Device discovery and policy"
- @subpage md_docs_2kernel-log "Structured kernel log delivery"
- @subpage md_docs_2observation-compatibility "Optional observation source adapters"
- @subpage md_docs_2runtime-tuning "Runtime kernel and service tuning"
