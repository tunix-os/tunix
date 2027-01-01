#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
set -e
trap 'echo network qualification failed' EXIT
set -x
v4() { test "$(resolve -4 "$1")" = "${2:-192.0.2.16}"; }
refuse() { if resolve -4 "$1"; then exit 1; fi; }
doh() { ip dns doh 10.0.2.2:@HTTPS@ "https://tunix-https.test/$1"; }
ip dns show
# An executable path and even UID 0 cannot substitute for the private
# service launch. The real child remains available after this refusal.
test -x /sbin/doh-srv
if /sbin/doh-srv --service-provider 1; then exit 1; fi
ip dns set 10.0.2.2:@PORT@
v4 classic.wt.
ip dns dnssec require
ip dns show
v4 signed.wt.
v4 leaf.secure.
v4 truncate.wt.
refuse bogus.wt.
refuse expired.wt.
refuse nodata.wt.
doh dns-query
ip dns dnssec require
ip dns show
v4 private.wt.
v4 leaf.secure.
test "$(resolve -6 ip6.wt.)" = 2001:db8::16
v4 alias.wt.
refuse bogus.wt.
refuse expired.wt.
refuse www.plain.
ip dns dnssec validate
v4 www.plain. 192.0.2.17
refuse bogus.wt.
doh aged
ip dns dnssec off
v4 aged.wt.
v4 aged.wt.
doh error
refuse private.wt.
ip dns doh 10.0.2.2:@HTTPS@ https://wrong.test/dns-query
refuse private.wt.
doh stall
ip dns dnssec require
refuse private.wt.
doh dns-query
v4 fresh.wt.

# A transport must not be able to fail over to another scope, or export
# protected upstreams to plain libc resolv.conf consumers.
cat >/tmp/policy <<EOF
nameserver 10.0.2.2:@PORT@
doh 10.0.2.2:@HTTPS@ https://tunix-https.test/error
route restricted.wt 1
EOF
ip dns load /tmp/policy
refuse restricted.wt.
v4 public.wt.
if ip dns export-resolv; then exit 1; fi
if ip dns routes-clear; then exit 1; fi
if ip dns doh 10.0.2.2:@HTTPS@ https://wrong.test@tunix-https.test/dns-query; then exit 1; fi
refuse restricted.wt.

# Move a cached name to a new generation. It must be queried again
# through its selected transport. Run unrelated and coalesced lookups.
doh dns-query
ip dns dnssec require
v4 public.wt.
pids=
for i in 1 2 3 4; do
    v4 shared.wt. &
    pids="$pids $!"
    v4 "batch$i.wt." &
    pids="$pids $!"
done
for pid in $pids; do wait "$pid"; done
v4 batch4.wt.

# Crash an idle child. The original private directory must be used to
# publish a different signed incarnation before any new requests succeed.
# The next incarnation can immediately reuse the old numeric PID.
provider() { ps -e -o pid,comm | while read -r pid name; do
    if [ "$name" = doh-srv ]; then echo "$pid"; fi
done; }
old=$(provider)
test -n "$old"
kill -9 "$old"
ready=no
for i in 1 2 3 4 5 6 7 8 9 10; do
    if v4 restarted.wt.; then ready=yes; break; fi
    read -t 1 ignored || :
done
test "$ready" = yes
test -n "$(provider)"
v4 recovered.wt.
trap - EXIT
echo secure-dns qualification passed
