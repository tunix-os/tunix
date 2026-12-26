#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
set -eu
export HOME=$PWD PATH=/usr/bin:/bin
rust-benchmark /usr/bin/rg
echo 'Rust native qualification passed'
