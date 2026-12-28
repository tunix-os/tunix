# VirGL wire definitions

The two MIT-licensed headers are from Mesa 26.3.1,
`src/virtio/virtio-gpu/`. See `ports/mesa/package.json` for the source
archive and hash. Preserve their Red Hat license notices when refreshing.
The protocol numbers describe wire objects and commands. They do not imply
device support or client authority.

The local capset 2 suffix in `virgl_hw.h` matches Mesa patch 0004 and
`tools/virgl/04-buffer-view-bytes.patch`. Only a renderer advertising
the exact `TBO1` tag accepts the byte offset and length encoding. Standard
views keep using the two inclusive texel indices.

After updating the pin, compare both headers with the patched Mesa tree and regenerate the
single-plane block layout table from that tree with
`python3 -B tools/virgl_formats.py /path/to/mesa > third_party/virgl/formats.inc`.
Review new formats against the renderer and the driver's layout tests before
qualifying them. Keep multi-plane video layouts out of the 3D texture API.
