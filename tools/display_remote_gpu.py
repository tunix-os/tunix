# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host-only second VirGL instance for the protected multi-device guest."""
from contextlib import contextmanager
import json
import subprocess
import time


@contextmanager
def remote_gpu(binary, work):
    socket = work / 'gpu.sock'
    descriptor = {'qom-type': 'x-vfio-user-server', 'id': 'server', 'device': 'gpu',
                  'socket': {'type': 'unix', 'path': str(socket)}}
    command = [binary, '-machine', 'x-remote,vfio-user=on', '-accel', 'kvm',
               '-nodefaults', '-display', 'egl-headless', '-device',
               'virtio-vga-gl,id=gpu,iommu_platform=on,max_outputs=1,xres=1024,yres=768',
               '-object', json.dumps(descriptor)]
    process = subprocess.Popen(command)
    try:
        deadline = time.monotonic() + 10
        while not socket.is_socket():
            if process.poll() is not None or time.monotonic() >= deadline:
                raise RuntimeError('second VirGL server did not publish its VFIO socket')
            time.sleep(.05)
        yield socket
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
