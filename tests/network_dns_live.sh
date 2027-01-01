#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
# This test contacts a public resolver. Production images set no such default.
set -e
trap 'echo network qualification failed' EXIT
set -x
ip dns doh 1.1.1.1 https://cloudflare-dns.com/dns-query
resolve -4 example.org.
ip dns dnssec require
ip dns show
resolve -4 example.org.
resolve -6 example.org.
resolve -4 www.iana.org.
trap - EXIT
echo secure-dns qualification passed
