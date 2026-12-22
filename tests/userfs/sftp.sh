#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

# Run inside a disposable OpenSSH fixture after provisioning its ordinary
# login and the matching host key. Both clients talk to the real SSH server.
set -eu
unset SSH_ASKPASS SSH_ASKPASS_REQUIRE DISPLAY
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
export XDG_RUNTIME_DIR=$(mktemp -d /tmp/sftp.XXXXXXXX)
. /usr/libexec/dbus-user-session
eval "$(ssh-agent -s)"
trap 'stop_session_bus; ssh-agent -k' EXIT
ssh-add /tmp/guest-key
mkdir -p /root/.ssh
# Pin this VM's freshly generated host key for both clients.
echo "127.0.0.1 $(cat /etc/ssh/ssh_host_ed25519_key.pub)" >/tmp/local-hosts
cp /tmp/local-hosts /root/.ssh/known_hosts
echo 'file transport through internal-sftp' >/tmp/upload
cp /tmp/upload /home/sshuser/upload
dir=$XDG_RUNTIME_DIR/remote
mkdir "$dir"
sshfs -f -o BatchMode=yes,StrictHostKeyChecking=yes,UserKnownHostsFile=/tmp/local-hosts \
      sshuser@127.0.0.1:/home/sshuser "$dir" &
pid=$!
for n in $(seq 1 200); do
    test ! -f "$dir/upload" || break
    kill -0 "$pid"
    sleep .05
done
cmp "$dir/upload" /tmp/upload
cat /tmp/sftp-data >"$dir/transfer"
mv "$dir/transfer" "$dir/renamed"
cmp /tmp/sftp-data /home/sshuser/renamed
cmp /tmp/sftp-data "$dir/renamed"
fusermount3 -u "$dir"
wait "$pid"
rmdir "$dir"
echo 'SSHFS SFTP read/write passed'

start_session_bus
uri=sftp://sshuser@127.0.0.1/home/sshuser
gio mount "$uri"
gio cat "$uri/upload" > /tmp/from-remote
cmp /tmp/from-remote /tmp/upload
projected=$(gvfs-probe path "$uri/renamed")
cmp /tmp/sftp-data "$projected"
# A redirected descriptor can be retired by dup2. The server must see the
# completed replacement immediately, even before the next provider RELEASE.
for text in 'via gvfsd-fuse' 'second' 'last replacement'; do
    echo "$text" >"$projected"
    grep -Fx "$text" /home/sshuser/renamed
done
gio remove "$uri/renamed"
test ! -e /home/sshuser/renamed
gio mount -u "$uri"
stop_session_bus
test ! -d "$XDG_RUNTIME_DIR/gvfs"
echo 'GVfs SFTP and POSIX projection passed'
