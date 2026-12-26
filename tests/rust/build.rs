// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

fn main() {
    assert_eq!(std::env::var("TARGET").unwrap(), "x86_64-unknown-tunix");
    println!("cargo:rerun-if-changed=abi.c");
    println!("cargo:rerun-if-changed=ffi.cpp");
    cc::Build::new().file("abi.c").compile("abi");
    cc::Build::new().cpp(true).file("ffi.cpp").compile("ffi");
}
