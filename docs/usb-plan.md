# USB implementation checkpoint

Approved scope: implement stages 1–7 autonomously, committing completed stages.
Kernel xHCI/USB ownership, signed userspace HID/input service, direct scoped IPC
into the existing terminal service. Follow hardware-delegation.md; no unsafe
physical assignment or DMA bypass. Controller execution and userspace USB remain unimplemented at this checkpoint.

1. Define typed controller/device/interface/endpoint and asynchronous transfer
   contracts. Survey actual Linkr descriptors and topology; do not assume boot
   keyboard protocol or a direct root-port connection.
2. Implement kernel xHCI initialization, DMA mappings, command/event/transfer
   rings, contexts, scratchpads, ports and remapped completion interrupts.
3. Implement bounded USB enumeration, composite interfaces, USB 2 hubs,
   disconnect/reconnect and transfer cancellation with proven hardware retirement.
4. Add signed HID/input role, scoped interface/endpoint handles, checked control
   requests and bounded report/completion transport; no raw controller authority.
5. Implement HID keyboard boot/report decoding, modifiers, rollover, repeat,
   LEDs and normalized input; adapt PS/2 without moving IRQ work into userspace.
6. Connect authorized input streams to the terminal service. Preserve foreground,
   signals, canonical/raw processing, peer-loss and overflow/resynchronization.
7. Run sanitizer/parser/lifecycle tests, QEMU USB keyboard tests with Intel/AMD
   IOMMUs, then native Linkr typing, BusyBox editing/job control and reconnection.

Commit each completed stage only with its validation recorded. A cancellation
request, timeout, device removal or dead process does not prove DMA retirement.
Use retained buffers/quarantine on uncertain hardware completion. No hard IRQ
allocation, parser work or blocking; no locks spanning backend waits.

Current state: delegation decision committed as 2fababd. N100 confirmed in Linux
through Linkr at implementation start; read-only lsusb/topology survey requested.
The initial contracts and descriptor boundary parser are present; stage 2 starts with xHCI controller execution.

Stage 1 foundation: internal typed transfer/class contracts and checked descriptor
walker added; make test-usb-descriptors passes ASan/UBSan. Linkr Linux survey
shows 1d6b:0104 high-speed composite gadget, three HID interfaces, bus 3 root
port 3 directly (no external hub). Keyboard is interface 0, class 3/subclass 1/protocol 1 (boot keyboard), report descriptor length 60; IN 0x81 and OUT 0x01 both have max packet 8, interval 4. Interface 1 is non-boot HID (report descriptor 68, IN 0x82, packet 7, interval 2); interface 2 is boot mouse (report descriptor 61, IN 0x83, packet 5, interval 4). Values transcribed from lsusb; native firmware enumeration must still validate them. Do not interpret high-speed bInterval as milliseconds.
No controller backend or userspace USB service is implemented yet.
